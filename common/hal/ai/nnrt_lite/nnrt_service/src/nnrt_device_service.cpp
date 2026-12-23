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

#include "nnrt_device_service.h"


#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <new>
#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "prepared_model_service.h"

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif
#ifndef MFD_NOEXEC_SEAL
#define MFD_NOEXEC_SEAL 0x0008U
#endif

namespace ohos {
namespace ai {
namespace inference {
namespace {

const char* SocketPathFromEnv()
{
    const char* path = getenv("NNRT_MEDIA_SOCKET");
    return (path != nullptr && path[0] != '\0') ? path : "/data/nnrt_media.sock";
}

int32_t ToNnrtReturnCode(Status status)
{
    switch (status) {
        case Status::OK:
            return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_SUCCESS);
        case Status::INVALID_ARGUMENT:
            return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_INVALID_PARAMETER);
        case Status::NOT_SUPPORTED:
            return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_NOT_SUPPORT);
        case Status::NO_MEMORY:
            return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_OUT_OF_MEMORY);
        case Status::NOT_FOUND:
            return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_INVALID_MODEL);
        case Status::BUSY:
            return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_DEVICE_BUSY);
        case Status::IO_ERROR:
            return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_SERVICE_ERROR);
        case Status::TIMEOUT:
            return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_TIME_OUT);
        case Status::DEVICE_UNAVAILABLE:
            return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_DEVICE_ERROR);
        case Status::INTERNAL_ERROR:
        default:
            return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_FAILED);
    }
}

}  // namespace

NnrtDeviceService::NnrtDeviceService()
    : client_(std::make_shared<InferenceClient>(SocketPathFromEnv()))
{
}

int32_t NnrtDeviceService::GetDeviceName(std::string& name)
{
    name = "NPU_NNIE";
    return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_SUCCESS);
}

int32_t NnrtDeviceService::GetVendorName(std::string& name)
{
    name = "hisilicon";
    return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_SUCCESS);
}

int32_t NnrtDeviceService::GetDeviceType(OHOS::HDI::Nnrt::V2_1::DeviceType& deviceType)
{
    deviceType = OHOS::HDI::Nnrt::V2_1::DeviceType::ACCELERATOR;
    return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_SUCCESS);
}

int32_t NnrtDeviceService::GetDeviceStatus(OHOS::HDI::Nnrt::V2_1::DeviceStatus& status)
{
    if (client_ == nullptr) {
        status = OHOS::HDI::Nnrt::V2_1::DeviceStatus::UNKNOWN;
        return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_SERVICE_ERROR);
    }
    QueryDeviceResponse response = {};
    Status ret = client_->QueryDevice(response);
    if (ret != Status::OK) {
        // Device enumeration must not force SDK initialization. A missing
        // service is reported as OFFLINE, not fabricated as AVAILABLE.
        status = OHOS::HDI::Nnrt::V2_1::DeviceStatus::OFFLINE;
        return ToNnrtReturnCode(ret);
    }
    status = static_cast<OHOS::HDI::Nnrt::V2_1::DeviceStatus>(response.deviceStatus);
    return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_SUCCESS);
}

int32_t NnrtDeviceService::GetSupportedOperation(const OHOS::HDI::Nnrt::V2_1::Model& model,
    std::vector<bool>& ops)
{
    // The L1 profile only supports a single offline Custom node. The actual
    // offline model is validated when PrepareOfflineModel is called; this
    // query must not claim general operator support.
    ops.assign(model.nodes.size(), false);
    return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_SUCCESS);
}

int32_t NnrtDeviceService::IsFloat16PrecisionSupported(bool& isSupported)
{
    isSupported = false;
    return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_SUCCESS);
}

int32_t NnrtDeviceService::IsPerformanceModeSupported(bool& isSupported)
{
    isSupported = false;
    return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_SUCCESS);
}

int32_t NnrtDeviceService::IsPrioritySupported(bool& isSupported)
{
    isSupported = false;
    return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_SUCCESS);
}

int32_t NnrtDeviceService::IsDynamicInputSupported(bool& isSupported)
{
    isSupported = false;
    return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_SUCCESS);
}

int32_t NnrtDeviceService::PrepareModel(const OHOS::HDI::Nnrt::V2_1::Model& model,
    const OHOS::HDI::Nnrt::V2_1::ModelConfig& config,
    std::shared_ptr<OHOS::HDI::Nnrt::V2_1::IPreparedModel>& preparedModel)
{
    static_cast<void>(model);
    static_cast<void>(config);
    preparedModel = nullptr;
    return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_NOT_SUPPORT);
}

int32_t NnrtDeviceService::IsModelCacheSupported(bool& isSupported)
{
    isSupported = false;
    return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_SUCCESS);
}

int32_t NnrtDeviceService::PrepareModelFromModelCache(
    const std::vector<OHOS::HDI::Nnrt::V2_1::SharedBuffer>& modelCache,
    const OHOS::HDI::Nnrt::V2_1::ModelConfig& config,
    std::shared_ptr<OHOS::HDI::Nnrt::V2_1::IPreparedModel>& preparedModel)
{
    static_cast<void>(modelCache);
    static_cast<void>(config);
    preparedModel = nullptr;
    return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_NOT_SUPPORT);
}

int32_t NnrtDeviceService::PrepareOfflineModel(
    const std::vector<OHOS::HDI::Nnrt::V2_1::SharedBuffer>& offlineModels,
    const OHOS::HDI::Nnrt::V2_1::ModelConfig& config,
    std::shared_ptr<OHOS::HDI::Nnrt::V2_1::IPreparedModel>& preparedModel)
{
    if (client_ == nullptr || offlineModels.size() != 1U) {
        preparedModel = nullptr;
        return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_INVALID_MODEL);
    }
    const auto& model = offlineModels[0];
    if (model.fd < 0 || model.dataSize == 0 || model.offset > model.bufferSize ||
        model.dataSize > (model.bufferSize - model.offset)) {
        preparedModel = nullptr;
        return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_INVALID_BUFFER);
    }

    std::vector<std::pair<std::string, std::vector<int8_t>>> extensions;
    extensions.reserve(config.extensions.size());
    for (const auto& extension : config.extensions) {
        extensions.emplace_back(extension.first, extension.second);
    }

    LoadModelResponse response = {};
    Status ret = client_->LoadModel(model.fd, model.bufferSize, model.offset, model.dataSize,
        config.enableFloat16, static_cast<int32_t>(config.mode), static_cast<int32_t>(config.priority),
        extensions, response);
    if (ret != Status::OK) {
        preparedModel = nullptr;
        return ToNnrtReturnCode(ret);
    }

    auto* service = new PreparedModelService(client_, response.handle, response);
    if (service == nullptr) {
        preparedModel = nullptr;
        return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_MEMORY_ERROR);
    }
    preparedModel = std::shared_ptr<OHOS::HDI::Nnrt::V2_1::IPreparedModel>(service);
    return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_SUCCESS);
}

int32_t NnrtDeviceService::AllocateBuffer(uint32_t length, OHOS::HDI::Nnrt::V2_1::SharedBuffer& buffer)
{
    buffer = { -1, 0U, 0U, 0U };
    if (length == 0U) {
        return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_INVALID_BUFFER_SIZE);
    }
    int fd = static_cast<int>(syscall(SYS_memfd_create, "nnrt-model", MFD_CLOEXEC | MFD_NOEXEC_SEAL));
    if (fd < 0) {
        fd = static_cast<int>(syscall(SYS_memfd_create, "nnrt-model", MFD_CLOEXEC));
    }
    if (fd < 0) {
        return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_OUT_OF_MEMORY);
    }
    if (ftruncate(fd, static_cast<off_t>(length)) != 0) {
        static_cast<void>(close(fd));
        return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_MEMORY_ERROR);
    }
    buffer = { fd, length, 0U, length };
    {
        std::lock_guard<std::mutex> lock(bufferMutex_);
        bufferFds_.insert(fd);
    }
    return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_SUCCESS);
}

int32_t NnrtDeviceService::ReleaseBuffer(const OHOS::HDI::Nnrt::V2_1::SharedBuffer& buffer)
{
    if (buffer.fd < 0) {
        return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_INVALID_BUFFER);
    }
    {
        std::lock_guard<std::mutex> lock(bufferMutex_);
        auto it = bufferFds_.find(buffer.fd);
        if (it == bufferFds_.end()) {
            return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_INVALID_BUFFER);
        }
        bufferFds_.erase(it);
    }
    static_cast<void>(close(buffer.fd));
    return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_SUCCESS);
}

}  // namespace inference
}  // namespace ai
}  // namespace ohos

extern "C" OHOS::HDI::Nnrt::V2_1::INnrtDevice* NnrtDeviceImplGetInstance()
{
    return new (std::nothrow) ohos::ai::inference::NnrtDeviceService();
}

extern "C" void NnrtDeviceImplRelease(OHOS::HDI::Nnrt::V2_1::INnrtDevice* impl)
{
    // The generated passthrough proxy owns each Get() instance with a
    // shared_ptr default deleter. NNRT never calls HDF Unload, so keep this
    // hook non-owning to avoid a second release of the same instance.
    static_cast<void>(impl);
}
