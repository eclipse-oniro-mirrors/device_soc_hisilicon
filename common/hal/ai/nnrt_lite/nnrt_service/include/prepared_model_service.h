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

#ifndef OHOS_AI_PREPARED_MODEL_SERVICE_H
#define OHOS_AI_PREPARED_MODEL_SERVICE_H

#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "nnrt/v2_1/iprepared_model.h"

#include "inference_client.h"

namespace ohos {
namespace ai {
namespace inference {

// Local IPreparedModel proxy. It owns a remote model handle and forwards Run
// and final release to Media; it never touches the SDK or model bytes.
class PreparedModelService : public OHOS::HDI::Nnrt::V2_1::IPreparedModel {
public:
    PreparedModelService(std::shared_ptr<InferenceClient> client, uint64_t handle,
        const LoadModelResponse& modelInfo);
    ~PreparedModelService() override;

    int32_t ExportModelCache(std::vector<OHOS::HDI::Nnrt::V2_1::SharedBuffer>& modelCache) override;
    int32_t GetInputDimRanges(std::vector<std::vector<uint32_t>>& minInputDims,
        std::vector<std::vector<uint32_t>>& maxInputDims) override;
    int32_t Run(const std::vector<OHOS::HDI::Nnrt::V2_1::IOTensor>& inputs,
        const std::vector<OHOS::HDI::Nnrt::V2_1::IOTensor>& outputs,
        std::vector<std::vector<int32_t>>& outputDims) override;

private:
    std::shared_ptr<InferenceClient> client_;
    uint64_t handle_;
    LoadModelResponse modelInfo_;
};

}  // namespace inference
}  // namespace ai
}  // namespace ohos

#endif  // OHOS_AI_PREPARED_MODEL_SERVICE_H
