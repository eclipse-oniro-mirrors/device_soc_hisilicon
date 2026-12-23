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
#include "svp_acl_executor.h"
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <limits>
#include <new>
#include <unistd.h>
#include "svp_acl.h"
#include "svp_acl_mdl.h"
#include "svp_acl_rt.h"
namespace ohos {
namespace ai {
namespace inference {
namespace {
constexpr size_t HUGE_BUFFER_THRESHOLD = 8U * 1024U * 1024U;
constexpr int INIT_WAIT_ITERATIONS = 30;
constexpr unsigned int INIT_WAIT_MICROSECONDS = 100000U;
constexpr size_t SVP_AUX_INPUT_COUNT = 2U;
constexpr size_t SVP_MIN_INPUT_COUNT = SVP_AUX_INPUT_COUNT + 1U;
constexpr size_t FLOAT_BYTES = sizeof(float);
void LogMsg(const char* format, ...)
{
    va_list args;
    va_start(args, format);
    int ret = vfprintf(stderr, format, args);
    va_end(args);
    if (ret < 0) {
        return;
    }
}
void LogInputDesc(size_t index, size_t size, size_t stride, const TensorDesc& desc)
{
    std::string dimsText;
    for (uint32_t j = 0U; j < desc.rank; ++j) {
        dimsText += (j == 0U ? "" : ",") + std::to_string(desc.dims[j]);
    }
    LogMsg("[MEDIA-INF] in[%zu] size=%zu stride=%zu dims=[%s]\n", index, size, stride, dimsText.c_str());
}
Status MapAclError(int ret)
{
    if (ret == SVP_ACL_SUCCESS) {
        return Status::OK;
    }
    return Status::INTERNAL_ERROR;
}
bool GetIoDesc(const svp_acl_mdl_desc* desc, bool input, size_t index, TensorDesc& out)
{
    svp_acl_mdl_io_dims dims = {};
    int ret = input ? svp_acl_mdl_get_input_dims(desc, index, &dims) :
        svp_acl_mdl_get_output_dims(desc, index, &dims);
    if (ret != SVP_ACL_SUCCESS || dims.dim_count > MAX_TENSOR_DIMS) {
        return false;
    }
    out = {};
    size_t nameLength = 0U;
    while (nameLength < (MAX_TENSOR_NAME - 1U) && dims.name[nameLength] != '\0') {
        out.name[nameLength] = dims.name[nameLength];
        ++nameLength;
    }
    out.rank = static_cast<uint32_t>(dims.dim_count);
    for (size_t i = 0; i < dims.dim_count; ++i) {
        if (dims.dims[i] <= 0 || dims.dims[i] > std::numeric_limits<int32_t>::max()) {
            return false;
        }
        out.dims[i] = static_cast<int32_t>(dims.dims[i]);
    }
    int dataType = input ? svp_acl_mdl_get_input_data_type(desc, index) :
        svp_acl_mdl_get_output_data_type(desc, index);
    out.dataType = dataType;
    out.format = 0;
    return true;
}
// The NNRT graph exposes only the logical (dense) input tensors; SVP may
// allocate padded rows for the same tensor.  Copy the dense rows into the
// padded stride and zero the tail, mirroring the old S1 PATCHED-STRIDE path.
bool CopyStridedRows(uint8_t* dst, size_t dstSize, size_t physStride, const TensorBuffer& src)
{
    if (physStride == 0U || dstSize % physStride != 0U) {
        return false;
    }
    size_t rows = dstSize / physStride;
    if (rows == 0U || src.size % rows != 0U) {
        return false;
    }
    size_t rowDense = src.size / rows;
    if (rowDense == 0U || rowDense > physStride) {
        return false;
    }
    static_cast<void>(std::fill_n(dst, dstSize, 0U));
    for (size_t r = 0U; r < rows; ++r) {
        static_cast<void>(std::copy_n(src.data + r * rowDense, rowDense, dst + r * physStride));
    }
    return true;
}
void ResolvePaddedDims(const TensorDesc& logical, const TensorDesc& phys, size_t& rows, size_t& rowLogical,
    size_t& rowPhysical)
{
    rows = 0U;
    rowLogical = 0U;
    rowPhysical = 0U;
    if (logical.rank == 0U || logical.rank != phys.rank) {
        return;
    }
    size_t diffCount = 0U;
    size_t diffIndex = logical.rank;
    for (size_t i = 0U; i < logical.rank; ++i) {
        if (logical.dims[i] <= 0 || phys.dims[i] <= 0) {
            return;
        }
        if (logical.dims[i] != phys.dims[i]) {
            ++diffCount;
            diffIndex = i;
            if (phys.dims[i] < logical.dims[i]) {
                return;
            }
        }
    }
    if (diffCount != 1U) {
        return;
    }
    size_t innerLogical = 1U;
    size_t innerPhysical = 1U;
    size_t outer = 1U;
    for (size_t i = 0U; i < diffIndex; ++i) {
        outer *= static_cast<size_t>(logical.dims[i]);
    }
    for (size_t i = diffIndex; i < logical.rank; ++i) {
        innerLogical *= static_cast<size_t>(logical.dims[i]);
        innerPhysical *= static_cast<size_t>(phys.dims[i]);
    }
    rowLogical = innerLogical * sizeof(float);
    rowPhysical = innerPhysical * sizeof(float);
    rows = outer;
}
bool CopyInputWithPadding(uint8_t* dst, size_t dstSize, size_t physStride, const TensorBuffer& src,
    const TensorDesc& phys)
{
    if (dst == nullptr || dstSize == 0U || src.data == nullptr || src.size == 0U) {
        return false;
    }
    if (src.size >= dstSize) {
        static_cast<void>(std::copy_n(src.data, dstSize, dst));
        return true;
    }
    if (CopyStridedRows(dst, dstSize, physStride, src)) {
        return true;
    }
    size_t rows = 0U;
    size_t rowLogical = 0U;
    size_t rowPhysical = 0U;
    ResolvePaddedDims(src.desc, phys, rows, rowLogical, rowPhysical);
    static_cast<void>(std::fill_n(dst, dstSize, 0U));
    if (rows > 0U && rowLogical > 0U && rowPhysical >= rowLogical &&
        rows * rowLogical == src.size && rows * rowPhysical == dstSize) {
        for (size_t r = 0U; r < rows; ++r) {
            static_cast<void>(std::copy_n(src.data + r * rowLogical, rowLogical, dst + r * rowPhysical));
        }
        return true;
    }
    static_cast<void>(std::copy_n(src.data, src.size, dst));
    return true;
}
}  // namespace
SvpAclExecutor::~SvpAclExecutor()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!models_.empty() && BindContext() != Status::OK) {
        LogMsg("[MEDIA-INF] destructor bind context failed, leaking %zu model slots\n", models_.size());
        models_.clear();
        return;
    }
    for (auto& entry : models_) {
        ReleaseSlot(entry.second);
    }
    models_.clear();
}
bool SvpAclExecutor::AllocateDeviceBuffer(void** buffer, size_t size)
{
    if (buffer == nullptr || size == 0U) {
        return false;
    }
    *buffer = nullptr;
    svp_acl_rt_mem_malloc_policy policy = size >= HUGE_BUFFER_THRESHOLD ?
        SVP_ACL_MEM_MALLOC_HUGE_FIRST : SVP_ACL_MEM_MALLOC_NORMAL_ONLY;
    if (svp_acl_rt_malloc_cached(buffer, size, policy) == SVP_ACL_SUCCESS && *buffer != nullptr) {
        return true;
    }
    *buffer = nullptr;
    return svp_acl_rt_malloc_cached(buffer, size, SVP_ACL_MEM_MALLOC_NORMAL_ONLY) == SVP_ACL_SUCCESS &&
        *buffer != nullptr;
}
Status SvpAclExecutor::EnsureReady()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (ready_) {
        return Status::OK;
    }
    // Media owns MPP initialization; wait briefly for the public resource node
    // instead of forcing a second SYS/VB initialization in the caller process.
    for (int i = 0; i < INIT_WAIT_ITERATIONS; ++i) {
        if (access("/proc/umap/sys_user", F_OK) == 0) {
            break;
        }
        static_cast<void>(usleep(INIT_WAIT_MICROSECONDS));
    }
    int ret = svp_acl_init(nullptr);
    if (ret != SVP_ACL_SUCCESS) {
        LogMsg("[MEDIA-INF] svp_acl_init failed rc=%d\n", ret);
        return Status::DEVICE_UNAVAILABLE;
    }
    ret = svp_acl_rt_set_device(0);
    if (ret != SVP_ACL_SUCCESS) {
        LogMsg("[MEDIA-INF] svp_acl_rt_set_device failed rc=%d\n", ret);
        return Status::DEVICE_UNAVAILABLE;
    }
    int contextRet = svp_acl_rt_get_current_context(&savedContext_);
    if (contextRet != SVP_ACL_SUCCESS || savedContext_ == nullptr) {
        LogMsg("[MEDIA-INF] get_current_context failed rc=%d\n", contextRet);
        return Status::DEVICE_UNAVAILABLE;
    }
    ready_ = true;
    return Status::OK;
}

Status SvpAclExecutor::BindContext()
{
    if (savedContext_ == nullptr) {
        return Status::DEVICE_UNAVAILABLE;
    }
    int ret = svp_acl_rt_set_current_context(savedContext_);
    if (ret != SVP_ACL_SUCCESS) {
        LogMsg("[MEDIA-INF] set_current_context failed rc=%d\n", ret);
        return Status::DEVICE_UNAVAILABLE;
    }
    return Status::OK;
}
Status SvpAclExecutor::BuildSlot(ModelSlot* slot, const std::vector<uint8_t>& modelBlob,
    LoadModelResponse& modelInfo)
{
    size_t modelSize = modelBlob.size();
    if (!AllocateDeviceBuffer(&slot->modelMem, modelSize)) {
        return Status::NO_MEMORY;
    }
    static_cast<void>(std::copy(modelBlob.begin(), modelBlob.end(), static_cast<uint8_t*>(slot->modelMem)));
    int ret = svp_acl_mdl_load_from_mem(slot->modelMem, modelSize, &slot->modelId);
    if (ret != SVP_ACL_SUCCESS) {
        LogMsg("[MEDIA-INF] mdl_load failed rc=%d size=%zu\n", ret, modelSize);
        return Status::INVALID_ARGUMENT;
    }
    slot->modelLoaded = true;
    slot->desc = svp_acl_mdl_create_desc();
    if (slot->desc == nullptr || svp_acl_mdl_get_desc(slot->desc, slot->modelId) != SVP_ACL_SUCCESS) {
        return Status::INTERNAL_ERROR;
    }
    slot->input = svp_acl_mdl_create_dataset();
    slot->output = svp_acl_mdl_create_dataset();
    if (slot->input == nullptr || slot->output == nullptr) {
        return Status::NO_MEMORY;
    }
    size_t inputCount = svp_acl_mdl_get_num_inputs(slot->desc);
    size_t outputCount = svp_acl_mdl_get_num_outputs(slot->desc);
    // Hi3403 SVP ACL appends task_buf/work_buf as the last two SDK inputs.
    if (inputCount < SVP_MIN_INPUT_COUNT) {
        return Status::INVALID_ARGUMENT;
    }
    slot->logicalInputCount = inputCount - SVP_AUX_INPUT_COUNT;
    if (inputCount == 0U || outputCount == 0U || inputCount > MAX_TENSORS || outputCount > MAX_TENSORS) {
        return Status::INVALID_ARGUMENT;
    }
    modelInfo = {};
    modelInfo.inputCount = static_cast<uint32_t>(slot->logicalInputCount);
    modelInfo.outputCount = static_cast<uint32_t>(outputCount);
    Status status = BindInputs(slot, modelInfo);
    if (status != Status::OK) {
        return status;
    }
    return BindOutputs(slot, modelInfo);
}
Status SvpAclExecutor::BindInputs(ModelSlot* slot, LoadModelResponse& modelInfo)
{
    size_t inputCount = svp_acl_mdl_get_num_inputs(slot->desc);
    for (size_t i = 0; i < inputCount; ++i) {
        size_t size = svp_acl_mdl_get_input_size_by_index(slot->desc, i);
        size_t stride = svp_acl_mdl_get_input_default_stride(slot->desc, i);
        if (size == 0U || stride == 0U) {
            return Status::INVALID_ARGUMENT;
        }
        void* buffer = nullptr;
        if (!AllocateDeviceBuffer(&buffer, size)) {
            return Status::NO_MEMORY;
        }
        auto* dataBuffer = svp_acl_create_data_buffer(buffer, size, stride);
        if (dataBuffer == nullptr || svp_acl_mdl_add_dataset_buffer(slot->input, dataBuffer) != SVP_ACL_SUCCESS) {
            if (dataBuffer != nullptr) {
                static_cast<void>(svp_acl_destroy_data_buffer(dataBuffer));
            }
            static_cast<void>(svp_acl_rt_free(buffer));
            return Status::NO_MEMORY;
        }
        slot->inputBuffers.push_back(dataBuffer);
        slot->inputSizes.push_back(size);
        slot->inputStrides.push_back(stride);
        if (!GetIoDesc(slot->desc, true, i, modelInfo.inputs[i])) {
            return Status::INTERNAL_ERROR;
        }
        modelInfo.inputs[i].bufferSize = static_cast<uint32_t>(size);
        modelInfo.inputs[i].dataSize = static_cast<uint32_t>(size);
        slot->inputDescs.push_back(modelInfo.inputs[i]);
        LogInputDesc(i, size, stride, modelInfo.inputs[i]);
    }
    return Status::OK;
}
Status SvpAclExecutor::BindOutputs(ModelSlot* slot, LoadModelResponse& modelInfo)
{
    size_t outputCount = svp_acl_mdl_get_num_outputs(slot->desc);
    for (size_t i = 0; i < outputCount; ++i) {
        size_t size = svp_acl_mdl_get_output_size_by_index(slot->desc, i);
        size_t stride = svp_acl_mdl_get_output_default_stride(slot->desc, i);
        if (size == 0U || stride == 0U) {
            return Status::INVALID_ARGUMENT;
        }
        void* buffer = nullptr;
        if (!AllocateDeviceBuffer(&buffer, size)) {
            return Status::NO_MEMORY;
        }
        auto* dataBuffer = svp_acl_create_data_buffer(buffer, size, stride);
        if (dataBuffer == nullptr || svp_acl_mdl_add_dataset_buffer(slot->output, dataBuffer) != SVP_ACL_SUCCESS) {
            if (dataBuffer != nullptr) {
                static_cast<void>(svp_acl_destroy_data_buffer(dataBuffer));
            }
            static_cast<void>(svp_acl_rt_free(buffer));
            return Status::NO_MEMORY;
        }
        slot->outputBuffers.push_back(dataBuffer);
        slot->outputSizes.push_back(size);
        slot->outputStrides.push_back(stride);
        if (!GetIoDesc(slot->desc, false, i, modelInfo.outputs[i])) {
            return Status::INTERNAL_ERROR;
        }
        modelInfo.outputs[i].bufferSize = static_cast<uint32_t>(size);
        modelInfo.outputs[i].dataSize = static_cast<uint32_t>(size);
        std::vector<int32_t> dims;
        for (uint32_t j = 0; j < modelInfo.outputs[i].rank; ++j) {
            dims.push_back(modelInfo.outputs[i].dims[j]);
        }
        slot->outputDims.push_back(std::move(dims));
    }
    return Status::OK;
}
Status SvpAclExecutor::LoadModel(const std::vector<uint8_t>& modelBlob, LoadModelResponse& modelInfo)
{
    Status ready = EnsureReady();
    if (ready != Status::OK) {
        return ready;
    }
    if (modelBlob.empty()) {
        return Status::INVALID_ARGUMENT;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    ready = BindContext();
    if (ready != Status::OK) {
        return ready;
    }
    auto* slot = new (std::nothrow) ModelSlot();
    if (slot == nullptr) {
        return Status::NO_MEMORY;
    }
    Status status = BuildSlot(slot, modelBlob, modelInfo);
    if (status != Status::OK) {
        ReleaseSlot(slot);
        return status;
    }
    modelInfo.handle = nextHandle_++;
    models_[modelInfo.handle] = slot;
    LogMsg("[MEDIA-INF] load handle=%llu model_id=%u inputs=%zu outputs=%zu\n",
        static_cast<unsigned long long>(modelInfo.handle), slot->modelId, modelInfo.inputCount,
        modelInfo.outputCount);
    return Status::OK;
}

Status SvpAclExecutor::BindRunInputs(ModelSlot* slot, const std::vector<TensorBuffer>& inputs)
{
    for (size_t i = 0; i < slot->inputSizes.size(); ++i) {
        void* destination = svp_acl_get_data_buffer_addr(slot->inputBuffers[i]);
        if (destination == nullptr) {
            return Status::INTERNAL_ERROR;
        }
        if (i < inputs.size()) {
            if (inputs[i].data == nullptr || inputs[i].size == 0U) {
                return Status::INVALID_ARGUMENT;
            }
            if (!CopyInputWithPadding(static_cast<uint8_t*>(destination), slot->inputSizes[i],
                slot->inputStrides[i], inputs[i], slot->inputDescs[i])) {
                return Status::INVALID_ARGUMENT;
            }
            if (inputs[i].size < slot->inputSizes[i]) {
                LogMsg("[MEDIA-INF] in[%zu] padded logical=%zu phys=%zu\n",
                    i, inputs[i].size, slot->inputSizes[i]);
            }
        } else {
            // Physical work/task inputs are not exposed by the mslite graph; keep them zero.
            static_cast<void>(std::fill_n(static_cast<uint8_t*>(destination), slot->inputSizes[i], 0U));
        }
        if (svp_acl_rt_mem_flush(destination, slot->inputSizes[i]) != SVP_ACL_SUCCESS) {
            return Status::INTERNAL_ERROR;
        }
    }
    return Status::OK;
}
Status SvpAclExecutor::ExecuteModel(ModelSlot* slot, uint64_t handle, size_t inputCount, size_t outputCount)
{
    LogMsg("[MEDIA-INF] run begin handle=%llu in=%zu out=%zu\n",
        static_cast<unsigned long long>(handle), inputCount, outputCount);
    int ret = svp_acl_mdl_execute(slot->modelId, slot->input, slot->output);
    LogMsg("[MEDIA-INF] run end handle=%llu rc=%d\n",
        static_cast<unsigned long long>(handle), ret);
    if (ret != SVP_ACL_SUCCESS) {
        LogMsg("[MEDIA-INF] mdl_execute failed rc=%d handle=%llu\n", ret,
            static_cast<unsigned long long>(handle));
        return Status::INTERNAL_ERROR;
    }
    return Status::OK;
}
Status SvpAclExecutor::ResolveOutputGeometry(const ModelSlot& slot, size_t index, size_t dense,
    size_t& rows, size_t& rowDense, size_t& stride) const
{
    const std::vector<int32_t>& dims = slot.outputDims[index];
    if (dims.empty()) {
        return Status::INTERNAL_ERROR;
    }
    rows = 1U;
    for (size_t d = 0U; d + 1U < dims.size(); ++d) {
        if (dims[d] <= 0 || rows > (std::numeric_limits<size_t>::max() / static_cast<size_t>(dims[d]))) {
            return Status::INTERNAL_ERROR;
        }
        rows *= static_cast<size_t>(dims[d]);
    }
    if (dims.back() <= 0) {
        return Status::INTERNAL_ERROR;
    }
    rowDense = static_cast<size_t>(dims.back()) * sizeof(float);
    if (rowDense == 0U || rows == 0U || rows > dense / rowDense || rows * rowDense != dense) {
        return Status::INVALID_ARGUMENT;
    }
    stride = slot.outputStrides[index];
    if (stride == 0U) {
        stride = rowDense;
    }
    if (stride < rowDense || slot.outputSizes[index] < rowDense ||
        (rows - 1U) > ((slot.outputSizes[index] - rowDense) / stride)) {
        return Status::INTERNAL_ERROR;
    }
    return Status::OK;
}
void SvpAclExecutor::CopyOutput(const ModelSlot& slot, size_t index, const uint8_t* source,
    uint8_t* destination, size_t rows, size_t rowDense, size_t stride) const
{
    size_t dense = rows * rowDense;
    if (stride == rowDense) {
        size_t copy = dense < slot.outputSizes[index] ? dense : slot.outputSizes[index];
        static_cast<void>(std::copy_n(source, copy, destination));
        return;
    }
    for (size_t r = 0U; r < rows; ++r) {
        static_cast<void>(std::copy_n(source + r * stride, rowDense, destination + r * rowDense));
    }
    LogMsg("[MEDIA-INF] out[%zu] deinterleave rows=%zu cols=%zu\n", index, rows, rowDense / sizeof(float));
}
Status SvpAclExecutor::FetchRunOutputs(ModelSlot* slot, const std::vector<TensorBuffer>& outputs)
{
    for (size_t i = 0; i < outputs.size(); ++i) {
        if (outputs[i].data == nullptr || outputs[i].size == 0U) {
            return Status::INVALID_ARGUMENT;
        }
        void* source = svp_acl_get_data_buffer_addr(slot->outputBuffers[i]);
        if (source == nullptr) {
            return Status::INTERNAL_ERROR;
        }
        if (svp_acl_rt_mem_invalidate(source, slot->outputSizes[i]) != SVP_ACL_SUCCESS) {
            return Status::INTERNAL_ERROR;
        }
        size_t rows = 0U;
        size_t rowDense = 0U;
        size_t stride = 0U;
        Status status = ResolveOutputGeometry(*slot, i, outputs[i].size, rows, rowDense, stride);
        if (status != Status::OK) {
            return status;
        }
        LogMsg("[MEDIA-INF] out[%zu] dense=%zu stride=%zu svp=%zu rows=%zu cols=%zu\n",
            i, outputs[i].size, stride, slot->outputSizes[i], rows, rowDense / sizeof(float));
        CopyOutput(*slot, i, static_cast<const uint8_t*>(source), outputs[i].data, rows, rowDense, stride);
    }
    return Status::OK;
}
Status SvpAclExecutor::RunModel(uint64_t handle, const std::vector<TensorBuffer>& inputs,
    const std::vector<TensorBuffer>& outputs, RunResponse& response)
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto iter = models_.find(handle);
    if (iter == models_.end()) {
        return Status::NOT_FOUND;
    }
    ModelSlot* slot = iter->second;
    if (inputs.size() != slot->logicalInputCount || outputs.size() != slot->outputSizes.size()) {
        return Status::INVALID_ARGUMENT;
    }
    Status contextStatus = BindContext();
    if (contextStatus != Status::OK) {
        return contextStatus;
    }
    Status status = BindRunInputs(slot, inputs);
    if (status != Status::OK) {
        return status;
    }
    status = ExecuteModel(slot, handle, inputs.size(), outputs.size());
    if (status != Status::OK) {
        return status;
    }
    status = FetchRunOutputs(slot, outputs);
    if (status != Status::OK) {
        return status;
    }
    response = {};
    response.outputCount = static_cast<uint32_t>(slot->outputDims.size());
    for (size_t i = 0; i < slot->outputDims.size(); ++i) {
        response.outputRanks[i] = static_cast<uint32_t>(slot->outputDims[i].size());
        for (size_t j = 0; j < slot->outputDims[i].size(); ++j) {
            response.outputDims[i][j] = slot->outputDims[i][j];
        }
    }
    return Status::OK;
}
Status SvpAclExecutor::UnloadModel(uint64_t handle)
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto iter = models_.find(handle);
    if (iter == models_.end()) {
        return Status::NOT_FOUND;
    }
    Status contextStatus = BindContext();
    if (contextStatus != Status::OK) {
        return contextStatus;
    }
    LogMsg("[MEDIA-INF] unload handle=%llu\n",
        static_cast<unsigned long long>(handle));
    ReleaseSlot(iter->second);
    models_.erase(iter);
    return Status::OK;
}
void SvpAclExecutor::ReleaseSlot(ModelSlot* slot)
{
    if (slot == nullptr) {
        return;
    }
    for (auto* buffer : slot->inputBuffers) {
        if (buffer != nullptr) {
            void* address = svp_acl_get_data_buffer_addr(buffer);
            static_cast<void>(svp_acl_destroy_data_buffer(buffer));
            if (address != nullptr) {
                static_cast<void>(svp_acl_rt_free(address));
            }
        }
    }
    for (auto* buffer : slot->outputBuffers) {
        if (buffer != nullptr) {
            void* address = svp_acl_get_data_buffer_addr(buffer);
            static_cast<void>(svp_acl_destroy_data_buffer(buffer));
            if (address != nullptr) {
                static_cast<void>(svp_acl_rt_free(address));
            }
        }
    }
    slot->inputBuffers.clear();
    slot->outputBuffers.clear();
    if (slot->input != nullptr) {
        static_cast<void>(svp_acl_mdl_destroy_dataset(slot->input));
    }
    if (slot->output != nullptr) {
        static_cast<void>(svp_acl_mdl_destroy_dataset(slot->output));
    }
    if (slot->desc != nullptr) {
        static_cast<void>(svp_acl_mdl_destroy_desc(slot->desc));
    }
    if (slot->modelMem != nullptr) {
        if (slot->modelLoaded) {
            static_cast<void>(svp_acl_mdl_unload(slot->modelId));
        }
        static_cast<void>(svp_acl_rt_free(slot->modelMem));
    }
    delete slot;
}
std::shared_ptr<InferenceExecutor> CreatePlatformExecutor()
{
    return std::make_shared<SvpAclExecutor>();
}

}  // namespace inference
}  // namespace ai
}  // namespace ohos
