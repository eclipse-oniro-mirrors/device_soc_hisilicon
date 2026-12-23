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

#ifndef OHOS_AI_INFERENCE_PROTOCOL_H
#define OHOS_AI_INFERENCE_PROTOCOL_H

#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace ohos {
namespace ai {
namespace inference {

// Wire protocol between the vendor HDI V2.1 local proxy (caller process) and
// the Media inference service. The protocol is intentionally narrow: it only
// carries offline model blobs, tensor metadata and buffer file descriptors.
// It must not carry OH_AI objects, LiteGraph structures, SDK handles, model
// paths, pre/post-processing parameters or timing fields.
constexpr uint32_t PROTOCOL_MAGIC = 0x4E4E5254U;  // "NNRT"
constexpr uint16_t PROTOCOL_VERSION = 1U;
constexpr uint32_t MAX_MESSAGE_SIZE = 4U * 1024U * 1024U;
constexpr uint32_t MAX_TENSORS = 16U;
constexpr uint32_t MAX_TENSOR_DIMS = 8U;
constexpr uint32_t MAX_TENSOR_NAME = 128U;
constexpr uint32_t MAX_EXTENSIONS = 16U;
constexpr uint32_t MAX_EXTENSION_BYTES = 64U * 1024U;
constexpr size_t MAX_FDS_PER_MESSAGE = (2U * MAX_TENSORS) + 1U;
constexpr uint32_t INVALID_HANDLE = 0U;
constexpr size_t MESSAGE_HEADER_WIRE_SIZE = 28U;
constexpr size_t TENSOR_DESC_WIRE_SIZE = 184U;

enum class Command : uint16_t {
    QUERY_DEVICE = 1,
    LOAD_MODEL = 2,
    RUN_MODEL = 3,
    UNLOAD_MODEL = 4,
};

// Status values are private to this transport. They are mapped to the
// original NNRT_ReturnCode by the vendor HDI implementation; no public OH_AI
// or HDI error value is added or changed.
enum class Status : int32_t {
    OK = 0,
    INVALID_ARGUMENT = -1,
    NOT_SUPPORTED = -2,
    NO_MEMORY = -3,
    NOT_FOUND = -4,
    BUSY = -5,
    IO_ERROR = -6,
    TIMEOUT = -7,
    INTERNAL_ERROR = -8,
    DEVICE_UNAVAILABLE = -9,
};

#pragma pack(push, 1)

struct MessageHeader {
    uint32_t magic;
    uint16_t version;
    uint16_t command;
    uint32_t requestId;
    int32_t status;
    uint32_t payloadSize;
    uint32_t fdCount;
    uint32_t reserved;
};

struct TensorDesc {
    char name[MAX_TENSOR_NAME];
    int32_t dataType;
    int32_t format;
    uint32_t rank;
    int32_t dims[MAX_TENSOR_DIMS];
    uint32_t bufferSize;
    uint32_t offset;
    uint32_t dataSize;
};

struct LoadModelRequest {
    uint32_t modelBufferSize;
    uint32_t modelOffset;
    uint32_t modelLength;
    uint8_t enableFloat16;
    int32_t performanceMode;
    int32_t priority;
    uint32_t extensionCount;
    // extensionCount name/value entries follow this fixed struct.
};

struct LoadModelResponse {
    uint64_t handle;
    uint32_t inputCount;
    uint32_t outputCount;
    TensorDesc inputs[MAX_TENSORS];
    TensorDesc outputs[MAX_TENSORS];
};

struct RunRequest {
    uint64_t handle;
    uint32_t inputCount;
    uint32_t outputCount;
    TensorDesc inputs[MAX_TENSORS];
    TensorDesc outputs[MAX_TENSORS];
};

struct RunResponse {
    uint32_t outputCount;
    int32_t outputDims[MAX_TENSORS][MAX_TENSOR_DIMS];
    uint32_t outputRanks[MAX_TENSORS];
};

struct UnloadRequest {
    uint64_t handle;
};

struct QueryDeviceResponse {
    uint32_t deviceType;
    uint32_t deviceStatus;
    uint8_t float16Supported;
    uint8_t performanceModeSupported;
    uint8_t prioritySupported;
    uint8_t dynamicInputSupported;
};

#pragma pack(pop)

static_assert(std::is_standard_layout<MessageHeader>::value, "MessageHeader must be standard layout");
static_assert(std::is_standard_layout<TensorDesc>::value, "TensorDesc must be standard layout");
static_assert(sizeof(MessageHeader) == MESSAGE_HEADER_WIRE_SIZE, "MessageHeader wire size changed");
static_assert(sizeof(TensorDesc) == TENSOR_DESC_WIRE_SIZE, "TensorDesc wire size changed");

inline bool IsValidCommand(uint16_t value)
{
    return value >= static_cast<uint16_t>(Command::QUERY_DEVICE) &&
        value <= static_cast<uint16_t>(Command::UNLOAD_MODEL);
}

inline bool IsValidHeader(const MessageHeader& header)
{
    return header.magic == PROTOCOL_MAGIC &&
        header.version == PROTOCOL_VERSION &&
        IsValidCommand(header.command) &&
        header.payloadSize <= MAX_MESSAGE_SIZE &&
        header.fdCount <= MAX_FDS_PER_MESSAGE;
}

inline bool IsValidTensorCount(uint32_t inputCount, uint32_t outputCount)
{
    return inputCount <= MAX_TENSORS && outputCount <= MAX_TENSORS &&
        (inputCount + outputCount) <= (2U * MAX_TENSORS);
}

inline bool IsValidTensorDesc(const TensorDesc& desc)
{
    if (desc.rank > MAX_TENSOR_DIMS || desc.offset > desc.bufferSize ||
        desc.dataSize > (desc.bufferSize - desc.offset)) {
        return false;
    }
    for (uint32_t i = 0; i < desc.rank; ++i) {
        if (desc.dims[i] <= 0) {
            return false;
        }
    }
    return true;
}

}  // namespace inference
}  // namespace ai
}  // namespace ohos

#endif  // OHOS_AI_INFERENCE_PROTOCOL_H
