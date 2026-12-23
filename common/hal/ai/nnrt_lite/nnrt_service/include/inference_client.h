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

#ifndef OHOS_AI_INFERENCE_CLIENT_H
#define OHOS_AI_INFERENCE_CLIENT_H

#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "inference_protocol.h"

namespace ohos {
namespace ai {
namespace inference {

// InferenceClient is private to the vendor HDI V2.1 implementation. It is not
// an application API and must not expose OH_AI, NNRT or SDK objects.
class InferenceClient {
public:
    explicit InferenceClient(std::string socketPath = "/data/nnrt_media.sock");
    ~InferenceClient();

    InferenceClient(const InferenceClient&) = delete;
    InferenceClient& operator=(const InferenceClient&) = delete;

    Status Connect();
    void Disconnect();
    bool IsConnected() const;

    Status QueryDevice(QueryDeviceResponse& response);
    Status LoadModel(int modelFd, uint32_t modelBufferSize, uint32_t modelOffset, uint32_t modelLength,
        bool enableFloat16, int32_t performanceMode, int32_t priority,
        const std::vector<std::pair<std::string, std::vector<int8_t>>>& extensions,
        LoadModelResponse& response);
    Status RunModel(uint64_t handle, const std::vector<TensorDesc>& inputs, const std::vector<TensorDesc>& outputs,
        const std::vector<int>& inputFds, const std::vector<int>& outputFds, RunResponse& response);
    Status UnloadModel(uint64_t handle);

private:
    Status ConnectLocked();
    void DisconnectLocked();
    Status SendRequest(Command command, const void* payload, uint32_t payloadSize,
        const std::vector<int>& fds, std::vector<uint8_t>& responsePayload);

    std::string socketPath_;
    int socketFd_ = -1;
    uint32_t nextRequestId_ = 1U;
    mutable std::mutex mutex_;
};

}  // namespace inference
}  // namespace ai
}  // namespace ohos

#endif  // OHOS_AI_INFERENCE_CLIENT_H
