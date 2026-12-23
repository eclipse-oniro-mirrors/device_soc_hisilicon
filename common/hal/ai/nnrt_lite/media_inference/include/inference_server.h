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

#ifndef OHOS_AI_INFERENCE_SERVER_H
#define OHOS_AI_INFERENCE_SERVER_H

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "inference_protocol.h"

namespace ohos {
namespace ai {
namespace inference {

struct TensorBuffer {
    uint8_t* data = nullptr;
    size_t size = 0;
    TensorDesc desc = {};
};

// Product SDK executor boundary. 3403 implements this with SVP ACL, 3516 with
// NNIE. The executor owns SDK models and hardware buffers; it never sees
// OH_AI/NNRT objects.
class InferenceExecutor {
public:
    virtual ~InferenceExecutor() = default;

    virtual Status EnsureReady() = 0;
    virtual Status LoadModel(const std::vector<uint8_t>& modelBlob, LoadModelResponse& modelInfo) = 0;
    virtual Status RunModel(uint64_t handle, const std::vector<TensorBuffer>& inputs,
        const std::vector<TensorBuffer>& outputs, RunResponse& response) = 0;
    virtual Status UnloadModel(uint64_t handle) = 0;
};

// Implemented by the selected SoC platform executor source file.
std::shared_ptr<InferenceExecutor> CreatePlatformExecutor();

class InferenceServer {
public:
    explicit InferenceServer(std::shared_ptr<InferenceExecutor> executor);
    ~InferenceServer();

    InferenceServer(const InferenceServer&) = delete;
    InferenceServer& operator=(const InferenceServer&) = delete;

    Status Start(const std::string& socketPath);
    void Stop();

private:
    struct ConnectionWorker {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> finished;
    };

    void ReapFinishedWorkersLocked();
    bool StartConnectionWorkerLocked(int fd);
    void AcceptLoop();
    void HandleConnection(int fd, const std::shared_ptr<std::atomic<bool>>& finished);
    Status DispatchQueryDevice(const std::vector<int>& fds, std::vector<uint8_t>& responsePayload);
    Status DispatchLoadModel(std::vector<uint8_t>& payload, const std::vector<int>& fds,
        std::vector<uint8_t>& responsePayload);
    Status DispatchRunModel(std::vector<uint8_t>& payload, const std::vector<int>& fds,
        const std::vector<uint64_t>& ownedHandles, std::vector<uint8_t>& responsePayload);
    Status DispatchUnloadModel(std::vector<uint8_t>& payload, const std::vector<int>& fds,
        const std::vector<uint64_t>& ownedHandles);
    Status Dispatch(MessageHeader& header, std::vector<uint8_t>& payload,
        const std::vector<int>& fds, const std::vector<uint64_t>& ownedHandles,
        std::vector<uint8_t>& responsePayload);

    void RemoveConnectionFd(int fd);

    std::shared_ptr<InferenceExecutor> executor_;
    std::string socketPath_;
    std::atomic<int> listenFd_ { -1 };
    std::atomic<bool> running_ { false };
    std::thread acceptThread_;
    std::mutex connectionsMutex_;
    std::vector<ConnectionWorker> connectionWorkers_;
    std::vector<int> connectionFds_;
};

}  // namespace inference
}  // namespace ai
}  // namespace ohos

#endif  // OHOS_AI_INFERENCE_SERVER_H
