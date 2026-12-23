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

#ifndef OHOS_AI_SVP_ACL_EXECUTOR_H
#define OHOS_AI_SVP_ACL_EXECUTOR_H

#include <cstdint>
#include <map>
#include <mutex>
#include <vector>

#include "inference_server.h"

struct svp_acl_mdl_desc;
struct svp_acl_mdl_dataset;
struct svp_acl_data_buffer;

namespace ohos {
namespace ai {
namespace inference {

// 3403 SVP ACL executor. All SDK calls are serialized; the Build/context is
// captured on first initialization and re-bound before every Run because
// svp_acl contexts are thread-local (validated on the board in v7).
class SvpAclExecutor : public InferenceExecutor {
public:
    SvpAclExecutor() = default;
    ~SvpAclExecutor() override;

    Status EnsureReady() override;
    Status LoadModel(const std::vector<uint8_t>& modelBlob, LoadModelResponse& modelInfo) override;
    Status RunModel(uint64_t handle, const std::vector<TensorBuffer>& inputs,
        const std::vector<TensorBuffer>& outputs, RunResponse& response) override;
    Status UnloadModel(uint64_t handle) override;

private:
    struct ModelSlot {
        uint32_t modelId = 0;
        bool modelLoaded = false;
        void* modelMem = nullptr;
        svp_acl_mdl_desc* desc = nullptr;
        svp_acl_mdl_dataset* input = nullptr;
        svp_acl_mdl_dataset* output = nullptr;
        std::vector<svp_acl_data_buffer*> inputBuffers;
        std::vector<svp_acl_data_buffer*> outputBuffers;
        std::vector<size_t> inputSizes;
        std::vector<size_t> inputStrides;
        std::vector<TensorDesc> inputDescs;
        size_t logicalInputCount = 0;
        std::vector<size_t> outputSizes;
        std::vector<size_t> outputStrides;
        std::vector<std::vector<int32_t>> outputDims;
    };

    Status BindContext();
    void ReleaseSlot(ModelSlot* slot);
    bool AllocateDeviceBuffer(void** buffer, size_t size);
    Status BuildSlot(ModelSlot* slot, const std::vector<uint8_t>& modelBlob, LoadModelResponse& modelInfo);
    Status BindInputs(ModelSlot* slot, LoadModelResponse& modelInfo);
    Status BindOutputs(ModelSlot* slot, LoadModelResponse& modelInfo);
    Status BindRunInputs(ModelSlot* slot, const std::vector<TensorBuffer>& inputs);
    Status ExecuteModel(ModelSlot* slot, uint64_t handle, size_t inputCount, size_t outputCount);
    Status ResolveOutputGeometry(const ModelSlot& slot, size_t index, size_t dense, size_t& rows,
        size_t& rowDense, size_t& stride) const;
    void CopyOutput(const ModelSlot& slot, size_t index, const uint8_t* source, uint8_t* destination,
        size_t rows, size_t rowDense, size_t stride) const;
    Status FetchRunOutputs(ModelSlot* slot, const std::vector<TensorBuffer>& outputs);

    std::mutex mutex_;
    std::map<uint64_t, ModelSlot*> models_;
    bool ready_ = false;
    void* savedContext_ = nullptr;
    uint64_t nextHandle_ = 1U;
};

}  // namespace inference
}  // namespace ai
}  // namespace ohos

#endif  // OHOS_AI_SVP_ACL_EXECUTOR_H
