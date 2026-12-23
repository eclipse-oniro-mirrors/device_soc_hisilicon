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

#include "nnie_executor.h"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <unistd.h>

#include "securec.h"

#include "hi_comm_svp.h"
#include "mpi_nnie.h"
#include "mpi_sys.h"
#include "mpi_vb.h"
#include "sample_comm_nnie.h"
#include "sample_comm_svp.h"

#include "msl2_wk.h"

namespace ohos {
namespace ai {
namespace inference {
namespace {

constexpr int32_t FLOAT32_DATA_TYPE = 43;  // NnrtTypes.idl DATA_TYPE_FLOAT32
constexpr float INPUT_QUANT_BASE = 4096.0f;
constexpr float QUANT_MAX = 32767.0f;
constexpr float QUANT_MIN = -32768.0f;
constexpr float QUANT_ROUND = 0.5f;
constexpr int64_t QUERY_BUDGET_MS = 12000;
constexpr uint32_t NNIE_RAW_STATUS_REG = 0x11104000U;
constexpr uint32_t FINISH_POLL_INTERVAL_US = 100000U;
constexpr uint32_t POISON_POLL_INTERVAL_US = 200000U;
constexpr uint32_t POISON_SETTLE_US = 100000U;
constexpr int64_t QUERY_FIRST_CALL_MS = 2000;
constexpr int64_t QUERY_CALL_INTERVAL_MS = 1000;
constexpr uint32_t MMIO_DONE_MASK = 0x1U;
constexpr uint32_t POISON_WORD_COUNT = 8U;
constexpr uint32_t POISON_PATTERN = 0x5A5A1234U;
constexpr int MEDIA_READY_RETRIES = 150;
constexpr unsigned int MEDIA_READY_INTERVAL_US = 100000U;
constexpr int MEDIA_READY_INTERVAL_MS = 100;
constexpr uint32_t US_PER_MS = 1000U;
constexpr int64_t MS_PER_SECOND = 1000;
constexpr int64_t NS_PER_MS = 1000000;
constexpr size_t IRQ_LINE_MAX = 512U;
constexpr int32_t NCHW_RANK = 4;
constexpr size_t DIM_INDEX_N = 0U;
constexpr size_t DIM_INDEX_C = 1U;
constexpr size_t DIM_INDEX_H = 2U;
constexpr size_t DIM_INDEX_W = 3U;

extern "C" int OsalInit(void) __asm__("osal_init");
extern "C" int SdkInit(void) __asm__("sdk_init");
extern "C" void *OsalIoremap(unsigned long addr, unsigned long size) __asm__("osal_ioremap");
extern "C" void OsalIounmap(void *addr, unsigned long size) __asm__("osal_iounmap");

void Log(const char *fmt, ...)
{
    const char *path = getenv("NNRT_MEDIA_LOG");
    if (path == nullptr || path[0] == '\0') {
        return;
    }
    FILE *file = fopen(path, "a");
    if (file == nullptr) {
        return;
    }
    va_list args;
    va_start(args, fmt);
    int ret = vfprintf(file, fmt, args);
    va_end(args);
    int newlineRet = fputc('\n', file);
    int closeRet = fclose(file);
    if (ret < 0 || newlineRet == EOF || closeRet != 0) {
        return;
    }
}

void LogIrqSnapshot(const char *tag)
{
    FILE *file = fopen("/proc/interrupts", "r");
    if (file == nullptr) {
        return;
    }
    char line[IRQ_LINE_MAX];
    while (fgets(line, sizeof(line), file) != nullptr) {
        if (strstr(line, "nnie") == nullptr && strstr(line, "hi_irq") == nullptr &&
            strstr(line, "svp") == nullptr) {
            continue;
        }
        const size_t len = strlen(line);
        if (len > 0U && line[len - 1U] == '\n') {
            line[len - 1U] = '\0';
        }
        Log("IRQ[%s]: %s", tag, line);
    }
    if (fclose(file) != 0) {
        return;
    }
}

volatile uint32_t *MapNnieRawStatus()
{
    void *mapped = OsalIoremap(NNIE_RAW_STATUS_REG, sizeof(uint32_t));
    if (mapped == nullptr) {
        Log("osal_ioremap(0x%x) failed, MMIO completion disabled", NNIE_RAW_STATUS_REG);
    }
    return static_cast<volatile uint32_t *>(mapped);
}

struct MmioUnmapGuard {
    explicit MmioUnmapGuard(volatile uint32_t *mapped) : ptr(mapped) {}
    ~MmioUnmapGuard()
    {
        if (ptr != nullptr) {
            OsalIounmap(const_cast<uint32_t *>(ptr), sizeof(uint32_t));
        }
    }
    volatile uint32_t *ptr;
};

int ReadPoisonChanged(SVP_DST_BLOB_S *dst)
{
    SAMPLE_COMM_SVP_FlushCache(dst->u64PhyAddr,
        reinterpret_cast<void *>(static_cast<uintptr_t>(dst->u64VirAddr)),
        dst->u32Num * dst->unShape.stWhc.u32Chn * dst->unShape.stWhc.u32Height * dst->u32Stride);
    HI_S32 *base = static_cast<HI_S32 *>(reinterpret_cast<void *>(static_cast<uintptr_t>(dst->u64VirAddr)));
    int changed = 0;
    for (uint32_t k = 0; k < POISON_WORD_COUNT; ++k) {
        if (base[k] != static_cast<HI_S32>(POISON_PATTERN)) {
            changed++;
        }
    }
    return changed;
}

int64_t NowMs()
{
    struct timespec ts = { 0, 0 };
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return static_cast<int64_t>(ts.tv_sec) * MS_PER_SECOND + ts.tv_nsec / NS_PER_MS;
}

// Media-hosted mode must not touch MPP: the existing media process owns
// SYS/VB/NNIE. Standalone modes are kept for probe/test binaries only.
Status EnsureSvpReady()
{
    const char *env = getenv("NNRT_NNIE_INIT");
    if (env == nullptr || env[0] == '\0') {
        env = getenv("SVP_NNIE_INIT");
    }
    const char *mode = (env != nullptr && env[0] != '\0') ? env : "none";
    if (strcmp(mode, "none") == 0) {
        // Lazy readiness: the service is preloaded before media_server's main,
        // so the first LOAD may arrive before MPP has created its proc nodes.
        for (int i = 0; i < MEDIA_READY_RETRIES; ++i) {
            if (access("/proc/umap/nnie", F_OK) == 0 || access("/proc/umap/sys_user", F_OK) == 0) {
                Log("media-hosted MPP ready after %d ms", i * MEDIA_READY_INTERVAL_MS);
                return Status::OK;
            }
            static_cast<void>(usleep(MEDIA_READY_INTERVAL_US));
        }
        Log("media-hosted MPP not observed; letting SDK report the real error");
        return Status::OK;
    }
    if (strcmp(mode, "sdk") == 0) {
        int flushFd = open("/dev/hi_irq", O_RDWR);
        Log("standalone sdk init: hi_irq fd=%d", flushFd);
        int flushRc = -1;
        if (flushFd >= 0) {
            flushRc = close(flushFd);
            flushFd = -1;
        }
        Log("standalone sdk init: hi_irq close=%d", flushRc);
        int osalRc = OsalInit();
        int sdkRc = SdkInit();
        HI_S32 checkRc = SAMPLE_COMM_SVP_CheckSysInit();
        Log("standalone sdk init: osal=%d sdk=%d check=%d", osalRc, sdkRc, static_cast<int32_t>(checkRc));
        return Status::OK;
    }
    if (strcmp(mode, "sys") == 0) {
        HI_S32 ret = HI_MPI_SYS_Init();
        Log("standalone sys init ret=%d", static_cast<int32_t>(ret));
        return (ret == HI_SUCCESS) ? Status::OK : Status::DEVICE_UNAVAILABLE;
    }
    Log("unknown NNRT_NNIE_INIT mode '%s', treated as none", mode);
    return Status::OK;
}

// Loads .wk bytes into NNIE MMZ memory; the model blob arrives from the HDI
// PrepareOfflineModel call, not from a file path.
HI_S32 LoadModelFromBuffer(const uint8_t *modelData, size_t modelSize, SAMPLE_SVP_NNIE_MODEL_S *nnieModel)
{
    if (modelData == nullptr || modelSize == 0U || nnieModel == nullptr) {
        return HI_ERR_SVP_NNIE_NULL_PTR;
    }
    HI_U64 phyAddr = 0;
    HI_VOID *virAddrVoid = nullptr;
    HI_CHAR name[] = "NNIE_MEDIA_MODEL";
    HI_S32 ret = SAMPLE_COMM_SVP_MallocMem(name, nullptr, &phyAddr, &virAddrVoid,
        static_cast<HI_U32>(modelSize));
    HI_U8 *virAddr = static_cast<HI_U8 *>(virAddrVoid);
    if (ret != HI_SUCCESS) {
        Log("MMZ alloc for model failed, size=%zu ret=0x%x", modelSize, static_cast<uint32_t>(ret));
        return ret;
    }
    nnieModel->stModelBuf.u32Size = static_cast<HI_U32>(modelSize);
    nnieModel->stModelBuf.u64PhyAddr = phyAddr;
    nnieModel->stModelBuf.u64VirAddr = reinterpret_cast<HI_U64>(virAddr);
    if (memcpy_s(virAddr, modelSize, modelData, modelSize) != EOK) {
        Log("copy model bytes failed");
        HI_U64 virAddrVal = reinterpret_cast<HI_U64>(virAddr);
        SAMPLE_SVP_MMZ_FREE(phyAddr, virAddrVal);
        nnieModel->stModelBuf.u32Size = 0;
        return HI_FAILURE;
    }
    SAMPLE_COMM_SVP_FlushCache(phyAddr, virAddr, modelSize);
    ret = HI_MPI_SVP_NNIE_LoadModel(&nnieModel->stModelBuf, &nnieModel->stModel);
    if (ret != HI_SUCCESS) {
        Log("HI_MPI_SVP_NNIE_LoadModel failed ret=0x%x", static_cast<uint32_t>(ret));
        HI_U64 virAddrVal = reinterpret_cast<HI_U64>(virAddr);
        SAMPLE_SVP_MMZ_FREE(phyAddr, virAddrVal);
        nnieModel->stModelBuf.u32Size = 0;
        return ret;
    }
    return HI_SUCCESS;
}

void SetTensorName(char *name, size_t size, const char *prefix, uint32_t index)
{
    if (snprintf_s(name, size, size - 1U, "%s%u", prefix, index) < 0) {
        name[0] = '\0';
    }
}

void QuantizeRow(const float *srcRow, HI_S32 *dstRow, uint32_t width)
{
    for (uint32_t w = 0; w < width; ++w) {
        float value = srcRow[w] * INPUT_QUANT_BASE;
        if (value > QUANT_MAX) {
            value = QUANT_MAX;
        }
        if (value < QUANT_MIN) {
            value = QUANT_MIN;
        }
        dstRow[w] = static_cast<HI_S32>(value + ((value >= 0.0f) ? QUANT_ROUND : -QUANT_ROUND));
    }
}

void QuantizeInput(const float *srcFloat, HI_S32 *s32Base, uint32_t chn, uint32_t height, uint32_t width,
    uint32_t strideInt)
{
    for (uint32_t c = 0; c < chn; ++c) {
        for (uint32_t h = 0; h < height; ++h) {
            QuantizeRow(srcFloat + (c * height + h) * width, s32Base + (c * height + h) * strideInt, width);
        }
    }
}

void DequantizeRow(const HI_S32 *srcRow, float *dstRow, uint32_t width)
{
    const float scale = 1.0f / INPUT_QUANT_BASE;
    for (uint32_t w = 0; w < width; ++w) {
        dstRow[w] = static_cast<float>(srcRow[w]) * scale;
    }
}

void DequantizePlane(const HI_S32 *base, float *outBase, uint32_t chn, uint32_t height, uint32_t width,
    uint32_t strideInt)
{
    for (uint32_t c = 0; c < chn; ++c) {
        const HI_S32 *plane = base + c * height * strideInt;
        float *outPlane = outBase + c * height * width;
        for (uint32_t h = 0; h < height; ++h) {
            DequantizeRow(plane + h * strideInt, outPlane + h * width, width);
        }
    }
}

}  // namespace

void NnieExecutor::FlushTaskBuf(ModelSlot &slot)
{
    SAMPLE_COMM_SVP_FlushCache(slot.nnieParam->astForwardCtrl[0].stTskBuf.u64PhyAddr,
        reinterpret_cast<void *>(static_cast<uintptr_t>(slot.nnieParam->astForwardCtrl[0].stTskBuf.u64VirAddr)),
        slot.nnieParam->astForwardCtrl[0].stTskBuf.u32Size);
}

void NnieExecutor::FlushOutputs(ModelSlot &slot, uint32_t dstNum)
{
    for (uint32_t j = 0; j < dstNum; ++j) {
        SVP_DST_BLOB_S *dst = &slot.nnieParam->astSegData[0].astDst[j];
        SAMPLE_COMM_SVP_FlushCache(dst->u64PhyAddr,
            reinterpret_cast<void *>(static_cast<uintptr_t>(dst->u64VirAddr)),
            dst->u32Num * dst->unShape.stWhc.u32Chn * dst->unShape.stWhc.u32Height * dst->u32Stride);
    }
}

void NnieExecutor::PrimePoison(ModelSlot &slot)
{
    SVP_DST_BLOB_S *dst = &slot.nnieParam->astSegData[0].astDst[0];
    HI_S32 *base = static_cast<HI_S32 *>(reinterpret_cast<void *>(static_cast<uintptr_t>(dst->u64VirAddr)));
    for (uint32_t k = 0; k < POISON_WORD_COUNT; ++k) {
        base[k] = static_cast<HI_S32>(POISON_PATTERN);
    }
    SAMPLE_COMM_SVP_FlushCache(dst->u64PhyAddr,
        reinterpret_cast<void *>(static_cast<uintptr_t>(dst->u64VirAddr)),
        dst->u32Num * dst->unShape.stWhc.u32Chn * dst->unShape.stWhc.u32Height * dst->u32Stride);
}

Status NnieExecutor::FeedInput(ModelSlot &slot, const TensorBuffer &input, size_t index)
{
    if (input.desc.dataType != FLOAT32_DATA_TYPE) {
        Log("input %zu dataType=%d (expect 43)", index, input.desc.dataType);
        return Status::INVALID_ARGUMENT;
    }
    SVP_SRC_BLOB_S *src = &slot.nnieParam->astSegData[0].astSrc[index];
    const uint32_t chn = src->unShape.stWhc.u32Chn;
    const uint32_t height = src->unShape.stWhc.u32Height;
    const uint32_t width = src->unShape.stWhc.u32Width;
    const uint32_t stride = src->u32Stride;
    const size_t needBytes = static_cast<size_t>(chn) * height * width * sizeof(float);
    if (input.data == nullptr || input.size < needBytes) {
        Log("input %zu too small: %zu < %zu", index, input.size, needBytes);
        return Status::INVALID_ARGUMENT;
    }
    if (src->enType != SVP_BLOB_TYPE_S32) {
        Log("unsupported src blob type %d", static_cast<int32_t>(src->enType));
        return Status::INVALID_ARGUMENT;
    }
    const float *srcFloat = reinterpret_cast<const float *>(input.data);
    HI_S32 *s32Base = static_cast<HI_S32 *>(reinterpret_cast<void *>(static_cast<uintptr_t>(src->u64VirAddr)));
    QuantizeInput(srcFloat, s32Base, chn, height, width, stride / sizeof(HI_S32));
    SAMPLE_COMM_SVP_FlushCache(src->u64PhyAddr,
        reinterpret_cast<void *>(static_cast<uintptr_t>(src->u64VirAddr)),
        src->u32Num * chn * height * stride);
    return Status::OK;
}

Status NnieExecutor::FetchOutput(ModelSlot &slot, const TensorBuffer &output, uint32_t index, RunResponse &response)
{
    SVP_DST_BLOB_S *dst = &slot.nnieParam->astSegData[0].astDst[index];
    SAMPLE_COMM_SVP_FlushCache(dst->u64PhyAddr,
        reinterpret_cast<void *>(static_cast<uintptr_t>(dst->u64VirAddr)),
        dst->u32Num * dst->unShape.stWhc.u32Chn * dst->unShape.stWhc.u32Height * dst->u32Stride);
    const uint32_t chn = dst->unShape.stWhc.u32Chn;
    const uint32_t height = dst->unShape.stWhc.u32Height;
    const uint32_t width = dst->unShape.stWhc.u32Width;
    const uint32_t strideInt = dst->u32Stride / sizeof(HI_S32);
    const size_t needBytes = static_cast<size_t>(chn) * height * width * sizeof(float);
    if (output.data == nullptr || output.size < needBytes) {
        Log("output %u too small: %zu < %zu", index, output.size, needBytes);
        return Status::INVALID_ARGUMENT;
    }
    const HI_S32 *base = static_cast<const HI_S32 *>(
        reinterpret_cast<void *>(static_cast<uintptr_t>(dst->u64VirAddr)));
    float *outBase = reinterpret_cast<float *>(output.data);
    DequantizePlane(base, outBase, chn, height, width, strideInt);
    response.outputRanks[index] = NCHW_RANK;
    response.outputDims[index][DIM_INDEX_N] = 1;
    response.outputDims[index][DIM_INDEX_C] = static_cast<int32_t>(chn);
    response.outputDims[index][DIM_INDEX_H] = static_cast<int32_t>(height);
    response.outputDims[index][DIM_INDEX_W] = static_cast<int32_t>(width);
    return Status::OK;
}

Status NnieExecutor::QueryForward(ModelSlot &slot, SVP_NNIE_HANDLE handle, HI_BOOL &finish)
{
    HI_S32 ret = HI_MPI_SVP_NNIE_Query(slot.nnieParam->astForwardCtrl[0].enNnieId, handle, &finish, HI_TRUE);
    if (ret == HI_SUCCESS || ret == HI_ERR_SVP_NNIE_QUERY_TIMEOUT) {
        return Status::OK;
    }
    Log("Query failed ret=0x%x", static_cast<uint32_t>(ret));
    return Status::DEVICE_UNAVAILABLE;
}

bool NnieExecutor::IsForwardFinished(ModelSlot &slot, volatile uint32_t *mmioRaw, int64_t nowMs,
    int64_t &lastPoisonMs)
{
    if (mmioRaw != nullptr && (*mmioRaw & MMIO_DONE_MASK) != 0U) {
        Log("finished by mmio");
        return true;
    }
    if (nowMs - lastPoisonMs < static_cast<int64_t>(POISON_POLL_INTERVAL_US / US_PER_MS)) {
        return false;
    }
    lastPoisonMs = nowMs;
    SVP_DST_BLOB_S *poisonDst = &slot.nnieParam->astSegData[0].astDst[0];
    if (ReadPoisonChanged(poisonDst) != static_cast<int>(POISON_WORD_COUNT)) {
        return false;
    }
    static_cast<void>(usleep(POISON_SETTLE_US));
    Log("finished by poison");
    return true;
}

void NnieExecutor::MarkForwardTimeout(ModelSlot &slot, int64_t elapsedMs)
{
    // The hardware task may still be writing MMZ. Never reuse this slot or
    // free its buffers after a timeout; mark it failed so a later RUN is
    // rejected and UNLOAD leaves the memory in place.
    Log("Query timeout after %lld ms, marking slot invalid", static_cast<long long>(elapsedMs));
    slot.invalid = true;
}

Status NnieExecutor::WaitForward(ModelSlot &slot, SVP_NNIE_HANDLE handle)
{
    // Map after forward submission and unmap on every return path; caching
    // the mapping from EnsureReady produced an unusable mapping on the board.
    volatile uint32_t *mmioRaw = MapNnieRawStatus();
    MmioUnmapGuard mmioGuard(mmioRaw);
    const int64_t startMs = NowMs();
    int64_t lastPoisonMs = startMs;
    int64_t lastQueryMs = startMs;
    HI_BOOL finish = HI_FALSE;
    bool timedOut = false;
    while (!timedOut) {
        const int64_t nowMs = NowMs();
        if (IsForwardFinished(slot, mmioRaw, nowMs, lastPoisonMs)) {
            return Status::OK;
        }
        if (nowMs - startMs > QUERY_BUDGET_MS) {
            MarkForwardTimeout(slot, nowMs - startMs);
            timedOut = true;
            break;
        }
        if (nowMs - startMs >= QUERY_FIRST_CALL_MS && nowMs - lastQueryMs >= QUERY_CALL_INTERVAL_MS) {
            lastQueryMs = nowMs;
            Status status = QueryForward(slot, handle, finish);
            if (status != Status::OK) {
                // The hardware task may still be running; keep this slot out
                // of service rather than allowing a later RUN to reuse it.
                slot.invalid = true;
                return status;
            }
            if (finish) {
                Log("finished by query");
                return Status::OK;
            }
        }
        static_cast<void>(usleep(FINISH_POLL_INTERVAL_US));
    }
    return timedOut ? Status::TIMEOUT : Status::OK;
}

NnieExecutor::ModelSlot::~ModelSlot()
{
    // A timed-out task may still own the MMZ buffers.  Never release or reuse
    // this slot; leak it deliberately (the process is the only owner) so a
    // late DMA completion cannot corrupt freed memory.
    if (invalid) {
        Log("leaking invalid NNIE slot after timeout to keep live DMA buffers");
        nnieModel = nullptr;
        nnieParam = nullptr;
        return;
    }
    // Reverse of the golden init order. Only tear down steps that succeeded:
    // ParamInit failure leaves a partially filled param that must not be
    // deinitialised, and LoadModel failure already freed the model buffer.
    if (nnieParam != nullptr && paramInited) {
        if (taskBufAdded) {
            static_cast<void>(HI_MPI_SVP_NNIE_RemoveTskBuf(&nnieParam->astForwardCtrl[0].stTskBuf));
        }
        static_cast<void>(SAMPLE_COMM_SVP_NNIE_ParamDeinit(nnieParam));
    }
    if (nnieModel != nullptr && modelLoaded) {
        static_cast<void>(SAMPLE_COMM_SVP_NNIE_UnloadModel(nnieModel));
    }
    delete nnieModel;
    delete nnieParam;
}

NnieExecutor::~NnieExecutor()
{
    std::lock_guard<std::mutex> lock(mutex_);
    models_.clear();
}

Status NnieExecutor::EnsureReady()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (ready_) {
        return readyStatus_;
    }
    readyStatus_ = EnsureSvpReady();
    ready_ = true;
    return readyStatus_;
}

void NnieExecutor::FillTensorDescs(ModelSlot &slot, LoadModelResponse &modelInfo) const
{
    const auto *model = slot.nnieParam->pstModel;
    const uint32_t srcNum = model->astSeg[0].u16SrcNum;
    const uint32_t dstNum = model->astSeg[0].u16DstNum;
    modelInfo.inputCount = srcNum;
    modelInfo.outputCount = dstNum;
    for (uint32_t i = 0; i < srcNum && i < MAX_TENSORS; ++i) {
        const SVP_SRC_BLOB_S &src = slot.nnieParam->astSegData[0].astSrc[i];
        TensorDesc &desc = modelInfo.inputs[i];
        SetTensorName(desc.name, sizeof(desc.name), "input", i);
        desc.dataType = FLOAT32_DATA_TYPE;
        desc.format = 0;  // NCHW
        desc.rank = NCHW_RANK;
        desc.dims[DIM_INDEX_N] = 1;
        desc.dims[DIM_INDEX_C] = static_cast<int32_t>(src.unShape.stWhc.u32Chn);
        desc.dims[DIM_INDEX_H] = static_cast<int32_t>(src.unShape.stWhc.u32Height);
        desc.dims[DIM_INDEX_W] = static_cast<int32_t>(src.unShape.stWhc.u32Width);
        desc.bufferSize = desc.dims[DIM_INDEX_C] * desc.dims[DIM_INDEX_H] * desc.dims[DIM_INDEX_W] *
            static_cast<int32_t>(sizeof(float));
        desc.offset = 0;
        desc.dataSize = desc.bufferSize;
    }
    for (uint32_t i = 0; i < dstNum && i < MAX_TENSORS; ++i) {
        const SVP_DST_BLOB_S &dst = slot.nnieParam->astSegData[0].astDst[i];
        TensorDesc &desc = modelInfo.outputs[i];
        SetTensorName(desc.name, sizeof(desc.name), "output", i);
        desc.dataType = FLOAT32_DATA_TYPE;
        desc.format = 0;  // NCHW
        desc.rank = NCHW_RANK;
        desc.dims[DIM_INDEX_N] = 1;
        desc.dims[DIM_INDEX_C] = static_cast<int32_t>(dst.unShape.stWhc.u32Chn);
        desc.dims[DIM_INDEX_H] = static_cast<int32_t>(dst.unShape.stWhc.u32Height);
        desc.dims[DIM_INDEX_W] = static_cast<int32_t>(dst.unShape.stWhc.u32Width);
        desc.bufferSize = desc.dims[DIM_INDEX_C] * desc.dims[DIM_INDEX_H] * desc.dims[DIM_INDEX_W] *
            static_cast<int32_t>(sizeof(float));
        desc.offset = 0;
        desc.dataSize = desc.bufferSize;
    }
}

Status NnieExecutor::LoadSlot(const uint8_t *wkBytes, size_t wkSize, LoadModelResponse &modelInfo,
    uint64_t &handle)
{
    auto slot = std::make_unique<ModelSlot>();
    slot->nnieModel = new (std::nothrow) SAMPLE_SVP_NNIE_MODEL_S();
    slot->nnieParam = new (std::nothrow) SAMPLE_SVP_NNIE_PARAM_S();
    if (slot->nnieModel == nullptr || slot->nnieParam == nullptr) {
        return Status::NO_MEMORY;
    }
    if (memset_s(slot->nnieModel, sizeof(*slot->nnieModel), 0, sizeof(*slot->nnieModel)) != EOK ||
        memset_s(slot->nnieParam, sizeof(*slot->nnieParam), 0, sizeof(*slot->nnieParam)) != EOK) {
        return Status::NO_MEMORY;
    }

    HI_S32 ret = LoadModelFromBuffer(wkBytes, wkSize, slot->nnieModel);
    if (ret != HI_SUCCESS) {
        return Status::NOT_FOUND;
    }
    slot->modelLoaded = true;

    SAMPLE_SVP_NNIE_CFG_S cfg;
    if (memset_s(&cfg, sizeof(cfg), 0, sizeof(cfg)) != EOK) {
        return Status::NO_MEMORY;
    }
    const uint32_t srcNum = slot->nnieModel->stModel.astSeg[0].u16SrcNum;
    cfg.u32MaxInputNum = (srcNum == 0U) ? 1U : srcNum;
    cfg.u32MaxRoiNum = 0U;
    for (uint32_t i = 0; i < SVP_NNIE_MAX_NET_SEG_NUM; ++i) {
        cfg.aenNnieCoreId[i] = SVP_NNIE_ID_0;
    }
    slot->nnieParam->pstModel = &slot->nnieModel->stModel;
    ret = SAMPLE_COMM_SVP_NNIE_ParamInit(&cfg, slot->nnieParam);
    if (ret != HI_SUCCESS) {
        Log("ParamInit failed ret=0x%x", static_cast<uint32_t>(ret));
        return Status::DEVICE_UNAVAILABLE;
    }
    slot->paramInited = true;
    if (HI_MPI_SVP_NNIE_AddTskBuf(&slot->nnieParam->astForwardCtrl[0].stTskBuf) != HI_SUCCESS) {
        Log("AddTskBuf failed");
        return Status::DEVICE_UNAVAILABLE;
    }
    slot->taskBufAdded = true;

    FillTensorDescs(*slot, modelInfo);
    handle = nextHandle_++;
    Log("loaded model handle=%llu src=%u dst=%u wk=%zu", static_cast<unsigned long long>(handle),
        modelInfo.inputCount, modelInfo.outputCount, wkSize);
    models_[handle] = std::move(slot);
    return Status::OK;
}

Status NnieExecutor::LoadModel(const std::vector<uint8_t> &modelBlob, LoadModelResponse &modelInfo)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!ready_) {
        readyStatus_ = EnsureSvpReady();
        ready_ = true;
    }
    if (readyStatus_ != Status::OK) {
        return readyStatus_;
    }
    if (modelBlob.empty()) {
        return Status::INVALID_ARGUMENT;
    }

    const uint8_t *wkBytes = modelBlob.data();
    size_t wkSize = modelBlob.size();
    svp_nnie::Msl2Reader reader(modelBlob.data(), modelBlob.size());
    if (reader.IsMsl2Model()) {
        const uint8_t *embedded = nullptr;
        size_t embeddedSize = 0U;
        if (!reader.FindWk(&embedded, &embeddedSize)) {
            Log("MSL2 container has no embedded .wk, size=%zu", modelBlob.size());
            return Status::INVALID_ARGUMENT;
        }
        wkBytes = embedded;
        wkSize = embeddedSize;
        Log("MSL2 container detected, embedded wk=%zu of %zu", wkSize, modelBlob.size());
    }

    modelInfo = {};
    uint64_t handle = INVALID_HANDLE;
    Status status = LoadSlot(wkBytes, wkSize, modelInfo, handle);
    if (status != Status::OK) {
        modelInfo = {};
        return status;
    }
    modelInfo.handle = handle;
    return Status::OK;
}

Status NnieExecutor::RunSlot(ModelSlot &slot, const std::vector<TensorBuffer> &inputs,
    const std::vector<TensorBuffer> &outputs, RunResponse &response)
{
    SVP_NNIE_MODEL_S *model = slot.nnieParam->pstModel;
    const uint32_t srcNum = model->astSeg[0].u16SrcNum;
    const uint32_t dstNum = model->astSeg[0].u16DstNum;
    if (inputs.size() != srcNum || outputs.size() != dstNum) {
        Log("Run tensor count mismatch: in=%zu/%u out=%zu/%u", inputs.size(), srcNum,
            outputs.size(), dstNum);
        return Status::INVALID_ARGUMENT;
    }
    for (size_t i = 0; i < inputs.size(); ++i) {
        Status status = FeedInput(slot, inputs[i], i);
        if (status != Status::OK) {
            return status;
        }
    }
    FlushTaskBuf(slot);
    FlushOutputs(slot, dstNum);
    PrimePoison(slot);
    LogIrqSnapshot("before-forward");
    SVP_NNIE_HANDLE handle = 0;
    HI_S32 ret = HI_MPI_SVP_NNIE_Forward(&handle, slot.nnieParam->astSegData[0].astSrc, model,
        slot.nnieParam->astSegData[0].astDst, &slot.nnieParam->astForwardCtrl[0], HI_TRUE);
    if (ret != HI_SUCCESS) {
        Log("Forward failed ret=0x%x", static_cast<uint32_t>(ret));
        return Status::DEVICE_UNAVAILABLE;
    }
    Status status = WaitForward(slot, handle);
    if (status != Status::OK) {
        return status;
    }
    LogIrqSnapshot("after-finish");
    for (uint32_t j = 0; j < dstNum; ++j) {
        status = FetchOutput(slot, outputs[j], j, response);
        if (status != Status::OK) {
            return status;
        }
    }
    response.outputCount = dstNum;
    return Status::OK;
}

Status NnieExecutor::RunModel(uint64_t handle, const std::vector<TensorBuffer> &inputs,
    const std::vector<TensorBuffer> &outputs, RunResponse &response)
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto iter = models_.find(handle);
    if (iter == models_.end()) {
        return Status::NOT_FOUND;
    }
    if (iter->second->invalid) {
        return Status::DEVICE_UNAVAILABLE;
    }
    return RunSlot(*iter->second, inputs, outputs, response);
}

Status NnieExecutor::UnloadModel(uint64_t handle)
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto iter = models_.find(handle);
    if (iter == models_.end()) {
        return Status::NOT_FOUND;
    }
    if (iter->second->invalid) {
        // A timed-out NNIE task may still own this memory.  Keep the slot
        // allocated and report failure rather than unmapping live DMA pages.
        Log("refusing to unload timed-out model handle=%llu", static_cast<unsigned long long>(handle));
        return Status::DEVICE_UNAVAILABLE;
    }
    models_.erase(iter);
    Log("unloaded model handle=%llu", static_cast<unsigned long long>(handle));
    return Status::OK;
}

std::shared_ptr<InferenceExecutor> CreatePlatformExecutor()
{
    return std::make_shared<NnieExecutor>();
}

}  // namespace inference
}  // namespace ai
}  // namespace ohos
