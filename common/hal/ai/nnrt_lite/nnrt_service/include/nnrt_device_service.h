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

#ifndef OHOS_AI_NNRT_DEVICE_SERVICE_H
#define OHOS_AI_NNRT_DEVICE_SERVICE_H

#include <memory>
#include <mutex>
#include <set>
#include <string>

#include "nnrt/v2_1/innrt_device.h"

#include "inference_client.h"

namespace ohos {
namespace ai {
namespace inference {

// Local vendor implementation of INnrtDevice. It never loads or initializes
// the NPU SDK in the caller process; model and execution requests are sent to
// the Media inference service through InferenceClient.
class NnrtDeviceService : public OHOS::HDI::Nnrt::V2_1::INnrtDevice {
public:
    NnrtDeviceService();
    ~NnrtDeviceService() override = default;

    int32_t GetDeviceName(std::string& name) override;
    int32_t GetVendorName(std::string& name) override;
    int32_t GetDeviceType(OHOS::HDI::Nnrt::V2_1::DeviceType& deviceType) override;
    int32_t GetDeviceStatus(OHOS::HDI::Nnrt::V2_1::DeviceStatus& status) override;
    int32_t GetSupportedOperation(const OHOS::HDI::Nnrt::V2_1::Model& model, std::vector<bool>& ops) override;
    int32_t IsFloat16PrecisionSupported(bool& isSupported) override;
    int32_t IsPerformanceModeSupported(bool& isSupported) override;
    int32_t IsPrioritySupported(bool& isSupported) override;
    int32_t IsDynamicInputSupported(bool& isSupported) override;
    int32_t PrepareModel(const OHOS::HDI::Nnrt::V2_1::Model& model,
        const OHOS::HDI::Nnrt::V2_1::ModelConfig& config,
        std::shared_ptr<OHOS::HDI::Nnrt::V2_1::IPreparedModel>& preparedModel) override;
    int32_t IsModelCacheSupported(bool& isSupported) override;
    int32_t PrepareModelFromModelCache(const std::vector<OHOS::HDI::Nnrt::V2_1::SharedBuffer>& modelCache,
        const OHOS::HDI::Nnrt::V2_1::ModelConfig& config,
        std::shared_ptr<OHOS::HDI::Nnrt::V2_1::IPreparedModel>& preparedModel) override;
    int32_t PrepareOfflineModel(const std::vector<OHOS::HDI::Nnrt::V2_1::SharedBuffer>& offlineModels,
        const OHOS::HDI::Nnrt::V2_1::ModelConfig& config,
        std::shared_ptr<OHOS::HDI::Nnrt::V2_1::IPreparedModel>& preparedModel) override;
    int32_t AllocateBuffer(uint32_t length, OHOS::HDI::Nnrt::V2_1::SharedBuffer& buffer) override;
    int32_t ReleaseBuffer(const OHOS::HDI::Nnrt::V2_1::SharedBuffer& buffer) override;

private:
    std::shared_ptr<InferenceClient> client_;
    std::mutex bufferMutex_;
    std::set<int> bufferFds_;
};

}  // namespace inference
}  // namespace ai
}  // namespace ohos

#endif  // OHOS_AI_NNRT_DEVICE_SERVICE_H
