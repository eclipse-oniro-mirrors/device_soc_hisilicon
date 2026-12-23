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

#include "inference_client.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

namespace ohos {
namespace ai {
namespace inference {
namespace {

constexpr int SOCKET_TIMEOUT_SECONDS = 5;
constexpr size_t IOV_COUNT = 2U;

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

bool SendWithFds(int fd, const MessageHeader& header, const std::vector<uint8_t>& payload,
    const std::vector<int>& fds)
{
    struct iovec iov[IOV_COUNT];
    iov[0].iov_base = const_cast<MessageHeader*>(&header);
    iov[0].iov_len = sizeof(header);
    iov[1].iov_base = payload.empty() ? nullptr : const_cast<uint8_t*>(payload.data());
    iov[1].iov_len = payload.size();

    struct msghdr msg = {};
    msg.msg_iov = iov;
    msg.msg_iovlen = payload.empty() ? 1U : IOV_COUNT;

    std::vector<uint8_t> control;
    if (!fds.empty()) {
        control.resize(CMSG_SPACE(sizeof(int) * fds.size()));
        msg.msg_control = control.data();
        msg.msg_controllen = control.size();
        struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(int) * fds.size());
        static_cast<void>(std::copy(fds.begin(), fds.end(), reinterpret_cast<int*>(CMSG_DATA(cmsg))));
    }

    ssize_t ret = sendmsg(fd, &msg, MSG_NOSIGNAL);
    if (ret < 0) {
        return false;
    }
    size_t sent = static_cast<size_t>(ret);
    size_t total = sizeof(header) + payload.size();
    if (sent == total) {
        return true;
    }
    if (sent < sizeof(header)) {
        return false;
    }
    return WriteExact(fd, payload.data() + (sent - sizeof(header)), total - sent);
}

void SerializeExtensions(const std::vector<std::pair<std::string, std::vector<int8_t>>>& extensions,
    std::vector<uint8_t>& payload)
{
    for (const auto& extension : extensions) {
        uint16_t nameLength = static_cast<uint16_t>(extension.first.size());
        uint32_t valueLength = static_cast<uint32_t>(extension.second.size());
        const auto* nameBytes = reinterpret_cast<const uint8_t*>(extension.first.data());
        const auto* valueBytes = reinterpret_cast<const uint8_t*>(extension.second.data());
        payload.insert(payload.end(), reinterpret_cast<const uint8_t*>(&nameLength),
            reinterpret_cast<const uint8_t*>(&nameLength) + sizeof(nameLength));
        payload.insert(payload.end(), nameBytes, nameBytes + nameLength);
        payload.insert(payload.end(), reinterpret_cast<const uint8_t*>(&valueLength),
            reinterpret_cast<const uint8_t*>(&valueLength) + sizeof(valueLength));
        payload.insert(payload.end(), valueBytes, valueBytes + valueLength);
    }
}

}  // namespace

InferenceClient::InferenceClient(std::string socketPath) : socketPath_(std::move(socketPath))
{
}

InferenceClient::~InferenceClient()
{
    Disconnect();
}

Status InferenceClient::Connect()
{
    std::lock_guard<std::mutex> lock(mutex_);
    return ConnectLocked();
}

Status InferenceClient::ConnectLocked()
{
    if (socketFd_ >= 0) {
        return Status::OK;
    }
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return Status::IO_ERROR;
    }
    struct timeval timeout = {};
    timeout.tv_sec = SOCKET_TIMEOUT_SECONDS;
    static_cast<void>(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)));
    static_cast<void>(setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)));

    struct sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    if (socketPath_.size() >= sizeof(addr.sun_path)) {
        static_cast<void>(close(fd));
        return Status::INVALID_ARGUMENT;
    }
    static_cast<void>(std::copy(socketPath_.begin(), socketPath_.end(), addr.sun_path));
    addr.sun_path[socketPath_.size()] = '\0';
    if (connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        static_cast<void>(close(fd));
        return Status::IO_ERROR;
    }
    socketFd_ = fd;
    return Status::OK;
}

void InferenceClient::Disconnect()
{
    std::lock_guard<std::mutex> lock(mutex_);
    DisconnectLocked();
}

void InferenceClient::DisconnectLocked()
{
    if (socketFd_ >= 0) {
        static_cast<void>(close(socketFd_));
        socketFd_ = -1;
    }
}

bool InferenceClient::IsConnected() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return socketFd_ >= 0;
}

Status InferenceClient::SendRequest(Command command, const void* payload, uint32_t payloadSize,
    const std::vector<int>& fds, std::vector<uint8_t>& responsePayload)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (socketFd_ < 0) {
        Status status = ConnectLocked();
        if (status != Status::OK) {
            return status;
        }
    }
    if (payloadSize > MAX_MESSAGE_SIZE || fds.size() > MAX_FDS_PER_MESSAGE) {
        return Status::INVALID_ARGUMENT;
    }

    MessageHeader header = {};
    header.magic = PROTOCOL_MAGIC;
    header.version = PROTOCOL_VERSION;
    header.command = static_cast<uint16_t>(command);
    header.requestId = nextRequestId_++;
    header.status = static_cast<int32_t>(Status::OK);
    header.payloadSize = payloadSize;
    header.fdCount = static_cast<uint32_t>(fds.size());

    std::vector<uint8_t> body;
    if (payloadSize > 0) {
        const auto* bytes = static_cast<const uint8_t*>(payload);
        body.assign(bytes, bytes + payloadSize);
    }
    if (!SendWithFds(socketFd_, header, body, fds)) {
        DisconnectLocked();
        return Status::IO_ERROR;
    }

    MessageHeader responseHeader = {};
    if (!ReadExact(socketFd_, &responseHeader, sizeof(responseHeader))) {
        DisconnectLocked();
        return Status::IO_ERROR;
    }
    if (!IsValidHeader(responseHeader) || responseHeader.requestId != header.requestId ||
        responseHeader.command != header.command || responseHeader.payloadSize > MAX_MESSAGE_SIZE) {
        DisconnectLocked();
        return Status::IO_ERROR;
    }
    responsePayload.resize(responseHeader.payloadSize);
    if (responseHeader.payloadSize > 0 &&
        !ReadExact(socketFd_, responsePayload.data(), responseHeader.payloadSize)) {
        DisconnectLocked();
        return Status::IO_ERROR;
    }
    return static_cast<Status>(responseHeader.status);
}

Status InferenceClient::QueryDevice(QueryDeviceResponse& response)
{
    std::vector<uint8_t> payload;
    Status status = SendRequest(Command::QUERY_DEVICE, nullptr, 0, {}, payload);
    if (status != Status::OK || payload.size() != sizeof(QueryDeviceResponse)) {
        return status == Status::OK ? Status::IO_ERROR : status;
    }
    static_cast<void>(std::copy_n(payload.data(), sizeof(response), reinterpret_cast<uint8_t*>(&response)));
    return Status::OK;
}

Status InferenceClient::LoadModel(int modelFd, uint32_t modelBufferSize, uint32_t modelOffset,
    uint32_t modelLength, bool enableFloat16, int32_t performanceMode, int32_t priority,
    const std::vector<std::pair<std::string, std::vector<int8_t>>>& extensions, LoadModelResponse& response)
{
    if (modelFd < 0 || modelLength == 0 || modelOffset > modelBufferSize ||
        modelLength > (modelBufferSize - modelOffset) || extensions.size() > MAX_EXTENSIONS) {
        return Status::INVALID_ARGUMENT;
    }
    LoadModelRequest request = {};
    request.modelBufferSize = modelBufferSize;
    request.modelOffset = modelOffset;
    request.modelLength = modelLength;
    request.enableFloat16 = enableFloat16 ? 1U : 0U;
    request.performanceMode = performanceMode;
    request.priority = priority;
    request.extensionCount = static_cast<uint32_t>(extensions.size());

    std::vector<uint8_t> payload(sizeof(request));
    static_cast<void>(std::copy_n(reinterpret_cast<const uint8_t*>(&request), sizeof(request), payload.data()));
    SerializeExtensions(extensions, payload);
    if (payload.size() > MAX_MESSAGE_SIZE) {
        return Status::INVALID_ARGUMENT;
    }

    std::vector<int> fds = {modelFd};
    std::vector<uint8_t> responsePayload;
    Status status = SendRequest(Command::LOAD_MODEL, payload.data(), static_cast<uint32_t>(payload.size()),
        fds, responsePayload);
    if (status != Status::OK || responsePayload.size() != sizeof(LoadModelResponse)) {
        return status == Status::OK ? Status::IO_ERROR : status;
    }
    static_cast<void>(std::copy_n(responsePayload.data(), sizeof(response), reinterpret_cast<uint8_t*>(&response)));
    if (response.inputCount > MAX_TENSORS || response.outputCount > MAX_TENSORS) {
        return Status::IO_ERROR;
    }
    for (uint32_t i = 0; i < response.inputCount; ++i) {
        if (!IsValidTensorDesc(response.inputs[i])) {
            return Status::IO_ERROR;
        }
    }
    for (uint32_t i = 0; i < response.outputCount; ++i) {
        if (!IsValidTensorDesc(response.outputs[i])) {
            return Status::IO_ERROR;
        }
    }
    return Status::OK;
}

Status InferenceClient::RunModel(uint64_t handle, const std::vector<TensorDesc>& inputs,
    const std::vector<TensorDesc>& outputs, const std::vector<int>& inputFds, const std::vector<int>& outputFds,
    RunResponse& response)
{
    if (handle == INVALID_HANDLE || inputs.size() > MAX_TENSORS || outputs.size() > MAX_TENSORS ||
        inputs.size() != inputFds.size() || outputs.size() != outputFds.size() ||
        (inputs.empty() && outputs.empty())) {
        return Status::INVALID_ARGUMENT;
    }
    RunRequest request = {};
    request.handle = handle;
    request.inputCount = static_cast<uint32_t>(inputs.size());
    request.outputCount = static_cast<uint32_t>(outputs.size());
    for (size_t i = 0; i < inputs.size(); ++i) {
        if (!IsValidTensorDesc(inputs[i])) {
            return Status::INVALID_ARGUMENT;
        }
        request.inputs[i] = inputs[i];
    }
    for (size_t i = 0; i < outputs.size(); ++i) {
        if (!IsValidTensorDesc(outputs[i])) {
            return Status::INVALID_ARGUMENT;
        }
        request.outputs[i] = outputs[i];
    }

    std::vector<int> fds;
    fds.reserve(inputFds.size() + outputFds.size());
    fds.insert(fds.end(), inputFds.begin(), inputFds.end());
    fds.insert(fds.end(), outputFds.begin(), outputFds.end());
    if (fds.size() > MAX_FDS_PER_MESSAGE) {
        return Status::INVALID_ARGUMENT;
    }

    std::vector<uint8_t> responsePayload;
    Status status = SendRequest(Command::RUN_MODEL, &request, sizeof(request), fds, responsePayload);
    if (status != Status::OK || responsePayload.size() != sizeof(RunResponse)) {
        return status == Status::OK ? Status::IO_ERROR : status;
    }
    static_cast<void>(std::copy_n(responsePayload.data(), sizeof(response), reinterpret_cast<uint8_t*>(&response)));
    if (response.outputCount > MAX_TENSORS) {
        return Status::IO_ERROR;
    }
    for (uint32_t i = 0; i < response.outputCount; ++i) {
        if (response.outputRanks[i] > MAX_TENSOR_DIMS) {
            return Status::IO_ERROR;
        }
    }
    return Status::OK;
}

Status InferenceClient::UnloadModel(uint64_t handle)
{
    if (handle == INVALID_HANDLE) {
        return Status::INVALID_ARGUMENT;
    }
    UnloadRequest request = {};
    request.handle = handle;
    std::vector<uint8_t> responsePayload;
    return SendRequest(Command::UNLOAD_MODEL, &request, sizeof(request), {}, responsePayload);
}

}  // namespace inference
}  // namespace ai
}  // namespace ohos
