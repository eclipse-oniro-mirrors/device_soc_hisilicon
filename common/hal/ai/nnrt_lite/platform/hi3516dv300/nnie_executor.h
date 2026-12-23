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

#ifndef OHOS_AI_NNIE_EXECUTOR_H
#define OHOS_AI_NNIE_EXECUTOR_H

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

#include "inference_server.h"

#include "sample_comm_nnie.h"

namespace ohos {
namespace ai {
namespace inference {

// 3516 NNIE executor. Runs inside the existing Media process, which owns the
// MPP SYS/VB/NNIE stack; this class never re-initialises MPP when
// NNRT_NNIE_INIT/SVP_NNIE_INIT is "none" (the normal Media-hosted mode).
// It owns the NNIE model/param and MMZ blobs, and serialises all SDK calls.
class NnieExecutor : public InferenceExecutor {
public:
    NnieExecutor() = default;
    ~NnieExecutor() override;

    Status EnsureReady() override;
    Status LoadModel(const std::vector<uint8_t>& modelBlob, LoadModelResponse& modelInfo) override;
    Status RunModel(uint64_t handle, const std::vector<TensorBuffer>& inputs,
        const std::vector<TensorBuffer>& outputs, RunResponse& response) override;
    Status UnloadModel(uint64_t handle) override;

private:
    struct ModelSlot {
        SAMPLE_SVP_NNIE_MODEL_S* nnieModel = nullptr;
        SAMPLE_SVP_NNIE_PARAM_S* nnieParam = nullptr;
        bool modelLoaded = false;
        bool paramInited = false;
        bool taskBufAdded = false;
        bool invalid = false;
        ~ModelSlot();
    };

    Status LoadSlot(const uint8_t* wkBytes, size_t wkSize, LoadModelResponse& modelInfo, uint64_t& handle);
    Status RunSlot(ModelSlot& slot, const std::vector<TensorBuffer>& inputs,
        const std::vector<TensorBuffer>& outputs, RunResponse& response);
    void FlushTaskBuf(ModelSlot& slot);
    void FlushOutputs(ModelSlot& slot, uint32_t dstNum);
    void PrimePoison(ModelSlot& slot);
    Status FeedInput(ModelSlot& slot, const TensorBuffer& input, size_t index);
    Status FetchOutput(ModelSlot& slot, const TensorBuffer& output, uint32_t index, RunResponse& response);
    Status QueryForward(ModelSlot& slot, SVP_NNIE_HANDLE handle, HI_BOOL& finish);
    bool IsForwardFinished(ModelSlot& slot, volatile uint32_t* mmioRaw, int64_t nowMs,
        int64_t& lastPoisonMs);
    void MarkForwardTimeout(ModelSlot& slot, int64_t elapsedMs);
    Status WaitForward(ModelSlot& slot, SVP_NNIE_HANDLE handle);
    void ReleaseSlot(ModelSlot* slot);
    void FillTensorDescs(ModelSlot& slot, LoadModelResponse& modelInfo) const;

    std::mutex mutex_;
    std::map<uint64_t, std::unique_ptr<ModelSlot>> models_;
    uint64_t nextHandle_ = 1U;
    bool ready_ = false;
    Status readyStatus_ = Status::DEVICE_UNAVAILABLE;
};

}  // namespace inference
}  // namespace ai
}  // namespace ohos

#endif  // OHOS_AI_NNIE_EXECUTOR_H
