/*
 * Copyright (c) 2026 Huawei Device Co., Ltd.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#include "inference_server.h"
#include <algorithm>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>
namespace ohos {
namespace ai {
namespace inference {
namespace {
constexpr uint32_t ROOT_UID = 0U;
constexpr uint32_t MEDIA_UID = 101U;
constexpr uint32_t IMAGE_APP_UID = 10000U;
constexpr uint32_t AUDIO_APP_UID = 10001U;
constexpr mode_t SOCKET_FILE_MODE = 0660;
constexpr mode_t SOCKET_FILE_MODE_OPEN = 0666;
constexpr int LISTEN_BACKLOG = 8;
constexpr int ACCEPT_POLL_TIMEOUT_MS = 200;
constexpr size_t MAX_CONNECTION_THREADS = 8U;
constexpr uint32_t MAX_MODEL_SIZE = 64U * 1024U * 1024U;
constexpr uint32_t DEVICE_TYPE_ACCELERATOR = 3U;
constexpr uint32_t DEVICE_STATUS_AVAILABLE = 0U;
struct Mapping {
    void* base = MAP_FAILED;
    size_t length = 0;
    uint8_t* data = nullptr;
};
void Unmap(Mapping& mapping)
{
    if (mapping.base != MAP_FAILED) {
        static_cast<void>(munmap(mapping.base, mapping.length));
    }
    mapping = {};
}
bool MapBuffer(int fd, uint32_t bufferSize, uint32_t offset, uint32_t dataSize, bool writable, Mapping& mapping)
{
    if (fd < 0 || bufferSize == 0U || offset > bufferSize || dataSize > (bufferSize - offset)) {
        return false;
    }
    struct stat statBuffer = {};
    if (fstat(fd, &statBuffer) != 0 || statBuffer.st_size < static_cast<off_t>(bufferSize)) {
        return false;
    }
    int prot = PROT_READ | (writable ? PROT_WRITE : 0);
    void* base = mmap(nullptr, bufferSize, prot, MAP_SHARED, fd, 0);
    if (base == MAP_FAILED) {
        return false;
    }
    mapping.base = base;
    mapping.length = bufferSize;
    mapping.data = static_cast<uint8_t*>(base) + offset;
    return true;
}
bool IsConfiguredUid(uint32_t uid)
{
    const char *configured = getenv("NNRT_ALLOWED_UIDS");
    if (configured == nullptr || configured[0] == '\0') {
        return false;
    }
    const char *cursor = configured;
    while (*cursor != '\0') {
        char *end = nullptr;
        unsigned long value = strtoul(cursor, &end, 10);
        if (end != cursor && value <= UINT32_MAX && static_cast<uint32_t>(value) == uid) {
            return true;
        }
        if (end == cursor) {
            break;
        }
        cursor = (*end == ',') ? end + 1 : end;
        if (*cursor == '\0') {
            break;
        }
    }
    return false;
}

bool IsAllowedPeer(int fd)
{
    struct ucred cred = {};
    socklen_t length = sizeof(cred);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &length) != 0) {
        return false;
    }
    return cred.uid == ROOT_UID || cred.uid == MEDIA_UID || cred.uid == IMAGE_APP_UID ||
        cred.uid == AUDIO_APP_UID || IsConfiguredUid(cred.uid);
}

// The peer check above is the real access gate. The socket is put in the
// product Media group when that group exists; otherwise it stays accessible
// to the whitelisted application uids and SO_PEERCRED rejects everyone else.
bool ConfigureSocketPermissions(const std::string& socketPath)
{
    struct group *mediaGroup = getgrnam("media");
    if (mediaGroup != nullptr && chown(socketPath.c_str(), ROOT_UID, mediaGroup->gr_gid) == 0) {
        return chmod(socketPath.c_str(), SOCKET_FILE_MODE) == 0;
    }
    return chmod(socketPath.c_str(), SOCKET_FILE_MODE_OPEN) == 0;
}

struct ConnectionFinishGuard {
    explicit ConnectionFinishGuard(std::shared_ptr<std::atomic<bool>> flag) : finished(std::move(flag)) {}
    ~ConnectionFinishGuard()
    {
        if (finished != nullptr) {
            finished->store(true);
        }
    }
    std::shared_ptr<std::atomic<bool>> finished;
};
bool ReadExact(int fd, void* data, size_t size)
{
    auto* cursor = static_cast<uint8_t*>(data);
    size_t done = 0;
    while (done < size) {
        ssize_t ret = recv(fd, cursor + done, size - done, 0);
        if (ret == 0) {
            return false;
        }
        if (ret < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        done += static_cast<size_t>(ret);
    }
    return true;
}
bool WriteExact(int fd, const void* data, size_t size)
{
    const auto* cursor = static_cast<const uint8_t*>(data);
    size_t done = 0;
    while (done < size) {
        ssize_t ret = send(fd, cursor + done, size - done, MSG_NOSIGNAL);
        if (ret < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        done += static_cast<size_t>(ret);
    }
    return true;
}
void CollectFds(struct msghdr& msg, std::vector<int>& fds)
{
    for (struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
        if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS) {
            continue;
        }
        size_t bytes = cmsg->cmsg_len - CMSG_LEN(0);
        for (size_t i = 0; i + sizeof(int) <= bytes; i += sizeof(int)) {
            int receivedFd = -1;
            static_cast<void>(std::copy_n(CMSG_DATA(cmsg) + i, sizeof(receivedFd),
                reinterpret_cast<uint8_t*>(&receivedFd)));
            fds.push_back(receivedFd);
        }
    }
}
void CloseFds(std::vector<int>& fds)
{
    for (int receivedFd : fds) {
        static_cast<void>(close(receivedFd));
    }
    fds.clear();
}
bool ReceiveMessage(int fd, MessageHeader& header, std::vector<uint8_t>& payload, std::vector<int>& fds)
{
    struct iovec iov = {};
    iov.iov_base = &header;
    iov.iov_len = sizeof(header);
    std::vector<uint8_t> control(CMSG_SPACE(sizeof(int) * MAX_FDS_PER_MESSAGE));
    struct msghdr msg = {};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control.data();
    msg.msg_controllen = control.size();
    ssize_t ret = recvmsg(fd, &msg, MSG_CMSG_CLOEXEC);
    if (ret < 0) {
        if (errno == EINTR) {
            return ReceiveMessage(fd, header, payload, fds);
        }
        return false;
    }
    CollectFds(msg, fds);
    if (ret == 0) {
        CloseFds(fds);
        return false;
    }
    if ((msg.msg_flags & MSG_CTRUNC) != 0) {
        CloseFds(fds);
        return false;
    }
    if (static_cast<size_t>(ret) < sizeof(header) && !ReadExact(fd, reinterpret_cast<uint8_t*>(&header) + ret,
        sizeof(header) - static_cast<size_t>(ret))) {
        CloseFds(fds);
        return false;
    }
    if (!IsValidHeader(header) || fds.size() != header.fdCount) {
        CloseFds(fds);
        return false;
    }
    payload.resize(header.payloadSize);
    if (header.payloadSize > 0U && !ReadExact(fd, payload.data(), header.payloadSize)) {
        CloseFds(fds);
        return false;
    }
    return true;
}

bool SendResponse(int fd, uint32_t requestId, uint16_t command, Status status, const std::vector<uint8_t>& payload)
{
    MessageHeader header = {};
    header.magic = PROTOCOL_MAGIC;
    header.version = PROTOCOL_VERSION;
    header.command = command;
    header.requestId = requestId;
    header.status = static_cast<int32_t>(status);
    header.payloadSize = static_cast<uint32_t>(payload.size());
    header.fdCount = 0U;
    if (!WriteExact(fd, &header, sizeof(header))) {
        return false;
    }
    return payload.empty() || WriteExact(fd, payload.data(), payload.size());
}
}  // namespace
InferenceServer::InferenceServer(std::shared_ptr<InferenceExecutor> executor)
    : executor_(std::move(executor))
{
}
InferenceServer::~InferenceServer()
{
    Stop();
}
Status InferenceServer::Start(const std::string& socketPath)
{
    if (running_.load() || executor_ == nullptr) {
        return Status::INVALID_ARGUMENT;
    }
    socketPath_ = socketPath;
    static_cast<void>(unlink(socketPath_.c_str()));
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return Status::IO_ERROR;
    }
    struct sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    if (socketPath_.size() >= sizeof(addr.sun_path)) {
        static_cast<void>(close(fd));
        return Status::INVALID_ARGUMENT;
    }
    static_cast<void>(std::copy(socketPath_.begin(), socketPath_.end(), addr.sun_path));
    addr.sun_path[socketPath_.size()] = '\0';
    if (bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        static_cast<void>(close(fd));
        return Status::IO_ERROR;
    }
    // Product-specific identity checks are performed with SO_PEERCRED.
    if (!ConfigureSocketPermissions(socketPath_)) {
        static_cast<void>(close(fd));
        static_cast<void>(unlink(socketPath_.c_str()));
        return Status::IO_ERROR;
    }
    if (listen(fd, LISTEN_BACKLOG) != 0) {
        static_cast<void>(close(fd));
        static_cast<void>(unlink(socketPath_.c_str()));
        return Status::IO_ERROR;
    }
    listenFd_.store(fd);
    running_.store(true);
    acceptThread_ = std::thread(&InferenceServer::AcceptLoop, this);
    return Status::OK;
}
void InferenceServer::Stop()
{
    if (!running_.exchange(false)) {
        return;
    }
    int listenFd = listenFd_.exchange(-1);
    if (listenFd >= 0) {
        static_cast<void>(shutdown(listenFd, SHUT_RDWR));
        static_cast<void>(close(listenFd));
    }
    if (acceptThread_.joinable()) {
        acceptThread_.join();
    }
    {
        std::lock_guard<std::mutex> lock(connectionsMutex_);
        for (int connectionFd : connectionFds_) {
            static_cast<void>(shutdown(connectionFd, SHUT_RDWR));
        }
    }
    for (auto& worker : connectionWorkers_) {
        if (worker.thread.joinable()) {
            worker.thread.join();
        }
    }
    connectionWorkers_.clear();
    {
        std::lock_guard<std::mutex> lock(connectionsMutex_);
        connectionFds_.clear();
    }
    static_cast<void>(unlink(socketPath_.c_str()));
}
void InferenceServer::RemoveConnectionFd(int fd)
{
    std::lock_guard<std::mutex> lock(connectionsMutex_);
    for (auto iter = connectionFds_.begin(); iter != connectionFds_.end(); ++iter) {
        if (*iter == fd) {
            connectionFds_.erase(iter);
            break;
        }
    }
}
void InferenceServer::ReapFinishedWorkersLocked()
{
    for (auto iter = connectionWorkers_.begin(); iter != connectionWorkers_.end();) {
        if (iter->finished != nullptr && iter->finished->load()) {
            if (iter->thread.joinable()) {
                iter->thread.join();
            }
            iter = connectionWorkers_.erase(iter);
        } else {
            ++iter;
        }
    }
}

bool InferenceServer::StartConnectionWorkerLocked(int fd)
{
    if (connectionWorkers_.size() >= MAX_CONNECTION_THREADS) {
        return false;
    }
    connectionFds_.push_back(fd);
    auto finished = std::make_shared<std::atomic<bool>>(false);
    ConnectionWorker worker;
    worker.thread = std::thread(&InferenceServer::HandleConnection, this, fd, finished);
    worker.finished = std::move(finished);
    connectionWorkers_.push_back(std::move(worker));
    return true;
}

void InferenceServer::AcceptLoop()
{
    while (running_.load()) {
        struct pollfd pollFd = {};
        pollFd.fd = listenFd_.load();
        pollFd.events = POLLIN;
        int ready = poll(&pollFd, 1, ACCEPT_POLL_TIMEOUT_MS);
        if (ready <= 0) {
            continue;
        }
        int fd = accept(listenFd_.load(), nullptr, nullptr);
        if (fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (!running_.load()) {
                break;
            }
            continue;
        }
        std::lock_guard<std::mutex> lock(connectionsMutex_);
        ReapFinishedWorkersLocked();
        if (!StartConnectionWorkerLocked(fd)) {
            static_cast<void>(close(fd));
        }
    }
}
void InferenceServer::HandleConnection(int fd, const std::shared_ptr<std::atomic<bool>>& finished)
{
    ConnectionFinishGuard finishGuard(finished);
    if (!IsAllowedPeer(fd)) {
        RemoveConnectionFd(fd);
        static_cast<void>(close(fd));
        return;
    }
    std::vector<uint64_t> ownedHandles;
    while (running_.load()) {
        MessageHeader header = {};
        std::vector<uint8_t> payload;
        std::vector<int> fds;
        if (!ReceiveMessage(fd, header, payload, fds)) {
            break;
        }
        std::vector<uint8_t> response;
        Status status = Dispatch(header, payload, fds, ownedHandles, response);
        for (int receivedFd : fds) {
            static_cast<void>(close(receivedFd));
        }
        if (status == Status::OK && static_cast<Command>(header.command) == Command::LOAD_MODEL &&
            response.size() == sizeof(LoadModelResponse)) {
            LoadModelResponse modelInfo = {};
            static_cast<void>(std::copy_n(response.data(), sizeof(modelInfo), reinterpret_cast<uint8_t*>(&modelInfo)));
            if (modelInfo.handle != INVALID_HANDLE) {
                ownedHandles.push_back(modelInfo.handle);
            }
        } else if (status == Status::OK && static_cast<Command>(header.command) == Command::UNLOAD_MODEL &&
            payload.size() == sizeof(UnloadRequest)) {
            UnloadRequest request = {};
            static_cast<void>(std::copy_n(payload.data(), sizeof(request), reinterpret_cast<uint8_t*>(&request)));
            ownedHandles.erase(std::remove(ownedHandles.begin(), ownedHandles.end(), request.handle),
                ownedHandles.end());
        }
        if (!SendResponse(fd, header.requestId, header.command, status, response)) {
            break;
        }
    }
    // LiteSptr has no-op deleters in the L1 HDI profile, so the local
    // prepared-model destructor cannot be relied on to send UNLOAD_MODEL.
    // Reclaim all models still owned by this connection here.
    for (uint64_t handle : ownedHandles) {
        static_cast<void>(executor_->UnloadModel(handle));
    }
    RemoveConnectionFd(fd);
    static_cast<void>(close(fd));
}
namespace {
bool MapRunBuffers(const RunRequest& request, const std::vector<int>& fds, std::vector<Mapping>& mappings)
{
    for (uint32_t i = 0; i < request.inputCount; ++i) {
        if (!MapBuffer(fds[i], request.inputs[i].bufferSize, request.inputs[i].offset,
            request.inputs[i].dataSize, false, mappings[i])) {
            return false;
        }
    }
    for (uint32_t i = 0; i < request.outputCount; ++i) {
        size_t index = request.inputCount + i;
        if (!MapBuffer(fds[index], request.outputs[i].bufferSize, request.outputs[i].offset,
            request.outputs[i].dataSize, true, mappings[index])) {
            return false;
        }
    }
    return true;
}
}  // namespace
Status InferenceServer::DispatchQueryDevice(const std::vector<int>& fds, std::vector<uint8_t>& responsePayload)
{
    if (!fds.empty()) {
        return Status::INVALID_ARGUMENT;
    }
    QueryDeviceResponse response = {};
    response.deviceType = DEVICE_TYPE_ACCELERATOR;
    response.deviceStatus = DEVICE_STATUS_AVAILABLE;
    response.float16Supported = 0U;
    response.performanceModeSupported = 0U;
    response.prioritySupported = 0U;
    response.dynamicInputSupported = 0U;
    responsePayload.resize(sizeof(response));
    static_cast<void>(std::copy_n(reinterpret_cast<const uint8_t*>(&response), sizeof(response),
        responsePayload.data()));
    return Status::OK;
}
Status InferenceServer::DispatchLoadModel(std::vector<uint8_t>& payload, const std::vector<int>& fds,
    std::vector<uint8_t>& responsePayload)
{
    if (payload.size() < sizeof(LoadModelRequest) || fds.size() != 1U) {
        return Status::INVALID_ARGUMENT;
    }
    LoadModelRequest request = {};
    static_cast<void>(std::copy_n(payload.data(), sizeof(request), reinterpret_cast<uint8_t*>(&request)));
    if (request.modelLength == 0U || request.modelLength > MAX_MODEL_SIZE) {
        return Status::INVALID_ARGUMENT;
    }
    Mapping model = {};
    if (!MapBuffer(fds[0], request.modelBufferSize, request.modelOffset, request.modelLength, false, model)) {
        return Status::INVALID_ARGUMENT;
    }
    std::vector<uint8_t> blob(model.data, model.data + request.modelLength);
    Unmap(model);
    if (executor_->EnsureReady() != Status::OK) {
        return Status::DEVICE_UNAVAILABLE;
    }
    LoadModelResponse response = {};
    Status status = executor_->LoadModel(blob, response);
    if (status != Status::OK) {
        return status;
    }
    responsePayload.resize(sizeof(response));
    static_cast<void>(std::copy_n(reinterpret_cast<const uint8_t*>(&response), sizeof(response),
        responsePayload.data()));
    return Status::OK;
}
Status InferenceServer::DispatchRunModel(std::vector<uint8_t>& payload, const std::vector<int>& fds,
    const std::vector<uint64_t>& ownedHandles, std::vector<uint8_t>& responsePayload)
{
    if (payload.size() != sizeof(RunRequest)) {
        return Status::INVALID_ARGUMENT;
    }
    RunRequest request = {};
    static_cast<void>(std::copy_n(payload.data(), sizeof(request), reinterpret_cast<uint8_t*>(&request)));
    if (std::find(ownedHandles.begin(), ownedHandles.end(), request.handle) == ownedHandles.end()) {
        return Status::INVALID_ARGUMENT;
    }
    if (!IsValidTensorCount(request.inputCount, request.outputCount) ||
        fds.size() != (request.inputCount + request.outputCount)) {
        return Status::INVALID_ARGUMENT;
    }
    std::vector<Mapping> mappings(request.inputCount + request.outputCount);
    if (!MapRunBuffers(request, fds, mappings)) {
        for (auto& mapping : mappings) {
            Unmap(mapping);
        }
        return Status::INVALID_ARGUMENT;
    }
    std::vector<TensorBuffer> inputs;
    std::vector<TensorBuffer> outputs;
    for (uint32_t i = 0; i < request.inputCount; ++i) {
        inputs.push_back({ mappings[i].data, request.inputs[i].dataSize, request.inputs[i] });
    }
    for (uint32_t i = 0; i < request.outputCount; ++i) {
        size_t index = request.inputCount + i;
        outputs.push_back({ mappings[index].data, request.outputs[i].dataSize, request.outputs[i] });
    }
    RunResponse response = {};
    Status status = executor_->RunModel(request.handle, inputs, outputs, response);
    for (auto& mapping : mappings) {
        Unmap(mapping);
    }
    if (status != Status::OK) {
        return status;
    }
    if (response.outputCount != request.outputCount) {
        return Status::INTERNAL_ERROR;
    }
    responsePayload.resize(sizeof(response));
    static_cast<void>(std::copy_n(reinterpret_cast<const uint8_t*>(&response), sizeof(response),
        responsePayload.data()));
    return Status::OK;
}
Status InferenceServer::DispatchUnloadModel(std::vector<uint8_t>& payload, const std::vector<int>& fds,
    const std::vector<uint64_t>& ownedHandles)
{
    if (payload.size() != sizeof(UnloadRequest) || !fds.empty()) {
        return Status::INVALID_ARGUMENT;
    }
    UnloadRequest request = {};
    static_cast<void>(std::copy_n(payload.data(), sizeof(request), reinterpret_cast<uint8_t*>(&request)));
    if (std::find(ownedHandles.begin(), ownedHandles.end(), request.handle) == ownedHandles.end()) {
        return Status::INVALID_ARGUMENT;
    }
    return executor_->UnloadModel(request.handle);
}
Status InferenceServer::Dispatch(MessageHeader& header, std::vector<uint8_t>& payload,
    const std::vector<int>& fds, const std::vector<uint64_t>& ownedHandles,
    std::vector<uint8_t>& responsePayload)
{
    switch (static_cast<Command>(header.command)) {
        case Command::QUERY_DEVICE:
            return DispatchQueryDevice(fds, responsePayload);
        case Command::LOAD_MODEL:
            return DispatchLoadModel(payload, fds, responsePayload);
        case Command::RUN_MODEL:
            return DispatchRunModel(payload, fds, ownedHandles, responsePayload);
        case Command::UNLOAD_MODEL:
            return DispatchUnloadModel(payload, fds, ownedHandles);
        default:
            return Status::NOT_SUPPORTED;
    }
}
}  // namespace inference
}  // namespace ai
}  // namespace ohos