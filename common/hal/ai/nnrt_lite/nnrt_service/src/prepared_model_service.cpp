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

#include "prepared_model_service.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <limits>

namespace ohos {
namespace ai {
namespace inference {
namespace {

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

bool ToTensorDesc(const OHOS::HDI::Nnrt::V2_1::IOTensor& tensor, TensorDesc& desc, int& fd)
{
    if (tensor.dimensions.size() > MAX_TENSOR_DIMS || tensor.name.size() >= MAX_TENSOR_NAME) {
        return false;
    }
    const auto& buffer = tensor.data;
    if (buffer.fd < 0 || buffer.offset > buffer.bufferSize || buffer.dataSize > (buffer.bufferSize - buffer.offset)) {
        return false;
    }
    desc = {};
    static_cast<void>(std::copy(tensor.name.begin(), tensor.name.end(), desc.name));
    desc.name[tensor.name.size()] = '\0';
    desc.dataType = static_cast<int32_t>(tensor.dataType);
    desc.format = static_cast<int32_t>(tensor.format);
    desc.rank = static_cast<uint32_t>(tensor.dimensions.size());
    for (size_t i = 0; i < tensor.dimensions.size(); ++i) {
        if (tensor.dimensions[i] <= 0) {
            return false;
        }
        desc.dims[i] = tensor.dimensions[i];
    }
    desc.bufferSize = buffer.bufferSize;
    desc.offset = buffer.offset;
    desc.dataSize = buffer.dataSize;
    fd = buffer.fd;
    return true;
}

}  // namespace

PreparedModelService::PreparedModelService(std::shared_ptr<InferenceClient> client, uint64_t handle,
    const LoadModelResponse& modelInfo)
    : client_(std::move(client)), handle_(handle), modelInfo_(modelInfo)
{
}

PreparedModelService::~PreparedModelService()
{
    if (client_ != nullptr && handle_ != INVALID_HANDLE) {
        static_cast<void>(client_->UnloadModel(handle_));
    }
}

int32_t PreparedModelService::ExportModelCache(
    std::vector<OHOS::HDI::Nnrt::V2_1::SharedBuffer>& modelCache)
{
    static_cast<void>(modelCache);
    return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_NOT_SUPPORT);
}

int32_t PreparedModelService::GetInputDimRanges(std::vector<std::vector<uint32_t>>& minInputDims,
    std::vector<std::vector<uint32_t>>& maxInputDims)
{
    minInputDims.clear();
    maxInputDims.clear();
    for (uint32_t i = 0; i < modelInfo_.inputCount; ++i) {
        const TensorDesc& desc = modelInfo_.inputs[i];
        std::vector<uint32_t> dims;
        dims.reserve(desc.rank);
        for (uint32_t j = 0; j < desc.rank; ++j) {
            dims.push_back(static_cast<uint32_t>(desc.dims[j]));
        }
        minInputDims.push_back(dims);
        maxInputDims.push_back(dims);
    }
    return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_SUCCESS);
}

int32_t PreparedModelService::Run(const std::vector<OHOS::HDI::Nnrt::V2_1::IOTensor>& inputs,
    const std::vector<OHOS::HDI::Nnrt::V2_1::IOTensor>& outputs,
    std::vector<std::vector<int32_t>>& outputDims)
{
    if (client_ == nullptr || handle_ == INVALID_HANDLE) {
        return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_INVALID_MODEL);
    }
    if (inputs.size() != modelInfo_.inputCount || outputs.size() != modelInfo_.outputCount) {
        return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_INVALID_TENSOR);
    }

    std::vector<TensorDesc> inputDescs(inputs.size());
    std::vector<TensorDesc> outputDescs(outputs.size());
    std::vector<int> inputFds;
    std::vector<int> outputFds;
    inputFds.reserve(inputs.size());
    outputFds.reserve(outputs.size());
    for (size_t i = 0; i < inputs.size(); ++i) {
        int fd = -1;
        if (!ToTensorDesc(inputs[i], inputDescs[i], fd)) {
            return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_INVALID_INPUT);
        }
        inputFds.push_back(fd);
    }
    for (size_t i = 0; i < outputs.size(); ++i) {
        int fd = -1;
        if (!ToTensorDesc(outputs[i], outputDescs[i], fd)) {
            return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_INVALID_OUTPUT);
        }
        outputFds.push_back(fd);
    }

    RunResponse response = {};
    Status status = client_->RunModel(handle_, inputDescs, outputDescs, inputFds, outputFds, response);
    if (status != Status::OK) {
        return ToNnrtReturnCode(status);
    }
    if (response.outputCount != outputs.size()) {
        return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_INVALID_OUTPUT);
    }
    outputDims.clear();
    outputDims.reserve(response.outputCount);
    for (uint32_t i = 0; i < response.outputCount; ++i) {
        std::vector<int32_t> dims;
        dims.reserve(response.outputRanks[i]);
        for (uint32_t j = 0; j < response.outputRanks[i]; ++j) {
            dims.push_back(response.outputDims[i][j]);
        }
        outputDims.push_back(std::move(dims));
    }
    return static_cast<int32_t>(OHOS::HDI::Nnrt::V2_1::NNRT_ReturnCode::NNRT_SUCCESS);
}

}  // namespace inference
}  // namespace ai
}  // namespace ohos
