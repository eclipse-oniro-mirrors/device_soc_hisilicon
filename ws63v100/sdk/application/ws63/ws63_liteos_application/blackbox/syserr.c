/*
 * Copyright (c) 2026 HiSilicon (Shanghai) Technologies CO., LIMITED.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 * Description: ws63 syserr layer. Reads the crash scene from the crash
 *              partition, validates the chip-side flag, parses structured
 *              fields, and maps event / error description / reset cause.
 *              Mirrors hi3861v100 hi_syserr for the blackbox adapter.
 */

#include <stdbool.h>
#include <stdint.h>

#include "blackbox.h"
#include "debug_print.h"
#include "non_os_reboot.h"
#include "partition.h"
#include "preserve.h"
#include "securec.h"
#include "sfc.h"

#include "syserr.h"
#include "syserr_proto.h"

/*
 * Serial prints. BBOX_PRINT_* comes from blackbox.h (HILOG) and is filtered on
 * ws63, so route everything through print_str() to keep the syserr layer
 * observable on the debug UART independently of hiview config.
 */
#ifdef BBOX_QUIET
#define SYSERR_PRINT_INFO(format, ...) \
    do {                               \
    } while (0)
#define SYSERR_PRINT_ERR(format, ...) \
    do {                              \
    } while (0)
#else
#define SYSERR_PRINT_INFO(format, ...) print_str("bbox: Info: " format, ##__VA_ARGS__)
#define SYSERR_PRINT_ERR(format, ...) \
    print_str("bbox: func: %s line: %d, Err: " format, __func__, __LINE__, ##__VA_ARGS__)
#endif

/*
 * Bounds-checked helper: refuse to read past the crash partition so that dirty
 * flash can't surface a "format-perfect, all-fields-populated" log from the
 * neighbouring id 0x10 partition (0x3FC000 +).
 */
static bool ReadCrashFlash(uint32_t base, uint32_t part_size, uint32_t offset, void* buf, uint32_t len)
{
    if ((len > part_size) || (offset > (part_size - len))) {
        SYSERR_PRINT_ERR("crash flash read OOB: offset 0x%x len %u, part_size 0x%x\n", offset, len, part_size);
        return false;
    }
    if (uapi_sfc_reg_read(base + offset, (uint8_t*)buf, len) != ERRCODE_SUCC) {
        SYSERR_PRINT_ERR("flash read failed, addr 0x%x, len %u\n", base + offset, len);
        return false;
    }
    return true;
}

/* CRC16-CCITT (x16+x12+x5+1, init 0) - same bit-by-bit form as CrashinfoCrc16() on the chip side. */
static uint16_t SyserrCrc16(uint16_t crc, const uint8_t* buf, uint32_t len)
{
    uint32_t i;
    int32_t j;

    if (buf == NULL) {
        return crc;
    }
    for (i = 0; i < len; i++) {
        crc ^= (uint16_t)((uint32_t)buf[i] << 8);
        for (j = 0; j < 8; j++) {
            crc = (crc & 0x8000U) ? (uint16_t)((crc << 1) ^ 0x1021U) : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

/*
 * Verify the CRC16 the chip side stored right after the data region
 * (|...data...|crc16(2B)|tail magic(4B)|). Reads the region back in 64B
 * chunks so no big buffer is needed. A mismatch means the record is torn or
 * dirty - reject it instead of parsing garbage.
 */
static bool VerifyCrashCrc(uint32_t base, uint32_t part_size, uint32_t data_off, uint32_t data_len)
{
    uint16_t crc = 0;
    uint16_t stored = 0;
    uint8_t buf[64];
    uint32_t pos = 0;

    if ((data_len == 0) || (data_off > part_size) || (data_len > (part_size - data_off))) {
        SYSERR_PRINT_ERR("bad data region: off 0x%x len %u, part 0x%x\n", data_off, data_len, part_size);
        return false;
    }
    while (pos < data_len) {
        uint32_t chunk = ((data_len - pos) > sizeof(buf)) ? sizeof(buf) : (data_len - pos);
        if (!ReadCrashFlash(base, part_size, data_off + pos, buf, chunk)) {
            return false;
        }
        crc = SyserrCrc16(crc, buf, chunk);
        pos += chunk;
    }
    /* stored crc sits at the end of the data region, before the tail magic */
    if (!ReadCrashFlash(base, part_size, data_off + data_len, &stored, sizeof(stored))) {
        return false;
    }
    if (crc != stored) {
        SYSERR_PRINT_ERR("crash record CRC mismatch: calc 0x%x stored 0x%x\n", crc, stored);
        return false;
    }
    return true;
}

/*
 * Read and validate the crash record header: magic, version, group_cnt, the
 * group_size[] table and data_len, then extract the block lengths the chip
 * side publishes in that table:
 *   group_size[4] = water line array bytes   (uint32 words)
 *   group_size[5] = task list block bytes
 *   group_size[6] = LosTaskCB array bytes
 *   group_size[8] = mem pool snapshot bytes
 * Only trust a non zero entry: on the 4KB overflow path the whole table is
 * zeros and the runtime kernel value is used instead.
 */
static bool ReadCrashHeader(uint32_t base, uint32_t part_size, uint32_t* offset, syserr_info_t* out)
{
    uint32_t group_cnt;
    uint32_t group_size[BBOX_CRASH_GROUP_CNT];
    uint32_t magic;
    uint32_t version;
    uint32_t data_len;

    /*
     * Header layout (as written by exception_riscv.c crashinfo_save):
     *   |4B magic("CRB1", written LAST as the completion flag)|4B version|
     *   |4B group_cnt|group_cnt*4B group_size[]|4B data_len| data region ...
     *   |4B task_name_len|task_name_len+1 bytes task name|ExcInfo|ExcContext|...
     * magic was already validated by crashinfo_status_get(); re-read as self check.
     */
    if (!ReadCrashFlash(base, part_size, *offset, &magic, sizeof(magic))) {
        return false;
    }
    if (magic != BBOX_CRASH_FLAG) {
        SYSERR_PRINT_ERR("bad crash magic: 0x%x\n", magic);
        return false;
    }
    *offset += sizeof(uint32_t);
    if (!ReadCrashFlash(base, part_size, *offset, &version, sizeof(version))) {
        return false;
    }
    if (version != BBOX_CRASH_VERSION) {
        SYSERR_PRINT_INFO("crash record version %u != %u, layout may differ\n", version, BBOX_CRASH_VERSION);
    }
    *offset += sizeof(uint32_t);
    if (!ReadCrashFlash(base, part_size, *offset, &group_cnt, sizeof(uint32_t))) {
        return false;
    }
    *offset += sizeof(uint32_t);
    if ((group_cnt == 0) || (group_cnt > BBOX_CRASH_GROUP_CNT)) {
        SYSERR_PRINT_ERR("unexpected group_cnt: %u\n", group_cnt);
        return false;
    }
    if (!ReadCrashFlash(base, part_size, *offset, group_size, sizeof(uint32_t) * group_cnt)) {
        return false;
    }
    (void)memcpy_s(out->group_size, sizeof(out->group_size), group_size, sizeof(uint32_t) * group_cnt);
    out->group_cnt = group_cnt;
    *offset += sizeof(uint32_t) * group_cnt;

    if ((group_cnt > 4) && (group_size[4] != 0)) {
        out->waterline_len = group_size[4];
    }
    if ((group_cnt > 5) && (group_size[5] != 0)) {
        out->task_info_size = group_size[5];
    }
    if ((group_cnt > 6) && (group_size[6] != 0)) {
        out->task_cb_size = group_size[6];
    }
    if ((group_cnt > 8) && (group_size[8] != 0)) {
        out->mem_status_size = group_size[8];
    } else {
        out->mem_status_size = BBOX_MEM_STATUS_SIZE;
    }

    /* data_len word closes the header; the data region follows it */
    if (!ReadCrashFlash(base, part_size, *offset, &data_len, sizeof(data_len))) {
        return false;
    }
    *offset += sizeof(uint32_t);
    if (!VerifyCrashCrc(base, part_size, *offset, data_len)) {
        return false;
    }
    return true;
}

/* Read the faulting task name and advance past it (name + terminating '\0'). */
static bool ReadCrashTaskName(uint32_t base, uint32_t part_size, uint32_t* offset, syserr_info_t* out)
{
    uint32_t task_name_len;

    if (!ReadCrashFlash(base, part_size, *offset, &task_name_len, sizeof(uint32_t))) {
        return false;
    }
    *offset += sizeof(uint32_t);
    if ((task_name_len > 0) && (task_name_len < BBOX_CRASH_TASK_NAME_MAX)) {
        if (!ReadCrashFlash(base, part_size, *offset, out->task_name, task_name_len)) {
            return false;
        }
    }
    out->task_name[BBOX_CRASH_TASK_NAME_MAX - 1] = '\0';
    /* chip side writes task_name_len + 1 bytes (incl. '\0'); advance by that */
    if ((task_name_len == UINT32_MAX) || (task_name_len + 1 > part_size) ||
        (*offset > (part_size - (task_name_len + 1)))) {
        SYSERR_PRINT_ERR("task_name_len=%u invalid, offset 0x%x / part 0x%x\n", task_name_len, *offset, part_size);
        return false;
    }
    *offset += task_name_len + 1;
    return true;
}

/* Read ExcInfo: phase / type / fault address / task id / nesting count. */
static bool ReadCrashExcInfo(uint32_t base, uint32_t part_size, uint32_t* offset, syserr_info_t* out)
{
    bbox_exc_info_t exc_info;

    if (!ReadCrashFlash(base, part_size, *offset, &exc_info, sizeof(exc_info))) {
        return false;
    }
    *offset += sizeof(exc_info);
    out->phase = exc_info.phase;
    out->type = exc_info.type;
    out->fault_addr = exc_info.fault_addr;
    out->thrd_pid = exc_info.thrd_pid;
    out->nest_cnt = exc_info.nest_cnt;
    return true;
}

/* Read the RISC-V exception context (36 registers) into the flat arrays. */
static bool ReadCrashExcContext(uint32_t base, uint32_t part_size, uint32_t* offset, syserr_info_t* out)
{
    bbox_exc_context_t exc_ctx;

    if (!ReadCrashFlash(base, part_size, *offset, &exc_ctx, sizeof(exc_ctx))) {
        return false;
    }
    *offset += sizeof(exc_ctx);
    out->mcause = exc_ctx.mcause;
    out->ccause = exc_ctx.ccause;
    out->mtval = exc_ctx.mtval;
    out->mepc = exc_ctx.mepc;
    out->mstatus = exc_ctx.mstatus;
    out->gp = exc_ctx.gp;
    out->tp = exc_ctx.tp;
    out->ra = exc_ctx.ra;
    out->sp = exc_ctx.sp;
    out->a[0] = exc_ctx.a0;
    out->a[1] = exc_ctx.a1;
    out->a[2] = exc_ctx.a2;
    out->a[3] = exc_ctx.a3;
    out->a[4] = exc_ctx.a4;
    out->a[5] = exc_ctx.a5;
    out->a[6] = exc_ctx.a6;
    out->a[7] = exc_ctx.a7;
    out->s[0] = exc_ctx.s0;
    out->s[1] = exc_ctx.s1;
    out->s[2] = exc_ctx.s2;
    out->s[3] = exc_ctx.s3;
    out->s[4] = exc_ctx.s4;
    out->s[5] = exc_ctx.s5;
    out->s[6] = exc_ctx.s6;
    out->s[7] = exc_ctx.s7;
    out->s[8] = exc_ctx.s8;
    out->s[9] = exc_ctx.s9;
    out->s[10] = exc_ctx.s10;
    out->s[11] = exc_ctx.s11;
    out->t[0] = exc_ctx.t0;
    out->t[1] = exc_ctx.t1;
    out->t[2] = exc_ctx.t2;
    out->t[3] = exc_ctx.t3;
    out->t[4] = exc_ctx.t4;
    out->t[5] = exc_ctx.t5;
    out->t[6] = exc_ctx.t6;
    return true;
}

/* Read the saved backtrace pairs and advance past the fixed-size stack area. */
static bool ReadCrashBacktrace(uint32_t base, uint32_t part_size, uint32_t* offset, syserr_info_t* out)
{
    uint32_t backtrace_cnt;
    uint32_t i;

    /* |4B count|count x (4B sp, 4B content)| padding to BBOX_CRASH_STACK_SAVE_SIZE| */
    if (!ReadCrashFlash(base, part_size, *offset, &backtrace_cnt, sizeof(uint32_t))) {
        return false;
    }
    if (backtrace_cnt > BBOX_CRASH_BACKTRACE_MAX) {
        backtrace_cnt = BBOX_CRASH_BACKTRACE_MAX;
    }
    out->backtrace_cnt = backtrace_cnt;
    for (i = 0; i < backtrace_cnt; i++) {
        uint32_t item_offset = *offset + sizeof(uint32_t) + i * sizeof(uint32_t) * 2;
        if (!ReadCrashFlash(base, part_size, item_offset, &out->backtrace_addr[i], sizeof(uint32_t))) {
            return false;
        }
        if (!ReadCrashFlash(
                base, part_size, item_offset + sizeof(uint32_t), &out->backtrace_content[i], sizeof(uint32_t))) {
            return false;
        }
    }
    *offset += BBOX_CRASH_STACK_SAVE_SIZE;
    return true;
}

/*
 * Read the water line array and advance the offset past it. Water line is
 * emitted verbatim: its per-word meaning is owned by the kernel and is not
 * documented in the open source tree, so interpreting it here would be
 * guesswork.
 */
static bool ReadCrashWaterline(uint32_t base, uint32_t part_size, uint32_t* offset, syserr_info_t* out)
{
    uint32_t i;

    if ((out->waterline_len != 0) && ((out->waterline_len % sizeof(uint32_t)) == 0)) {
        uint32_t words = out->waterline_len / (uint32_t)sizeof(uint32_t);
        if (words > BBOX_CRASH_WATERLINE_MAX) {
            words = BBOX_CRASH_WATERLINE_MAX;
        }
        /*
         * Clamp declared word count to what actually fits in the partition
         * from current offset; dirty flash can publish a wildly inflated
         * waterline_len whose ReadCrashFlash calls would all OOB-fail and
         * abort the whole parse.
         */
        uint32_t avail = (*offset <= part_size - sizeof(uint32_t)) ? ((part_size - *offset) / sizeof(uint32_t)) : 0;
        if (words > avail) {
            SYSERR_PRINT_INFO("waterline words clamped: declared %u, fit %u\n", words, avail);
            words = avail;
        }
        for (i = 0; i < words; i++) {
            if (!ReadCrashFlash(
                    base, part_size, *offset + (i * sizeof(uint32_t)), &out->waterline[i], sizeof(uint32_t))) {
                return false;
            }
        }
        out->waterline_cnt = words;
    }
    /*
     * Advance guard: check overflow on addition AND that waterline_len fits
     * in the partition remainder. Out->waterline_len may come either from
     * group_size[4] (flash-declared) or from OsTaskWaterLineArrayGet (runtime,
     * which is always sane - still defend for clarity).
     */
    if ((*offset > UINT32_MAX - out->waterline_len) || (out->waterline_len > (part_size - *offset))) {
        SYSERR_PRINT_ERR(
            "waterline_len=0x%x invalid, offset 0x%x / part 0x%x\n", out->waterline_len, *offset, part_size);
        return false;
    }
    *offset += out->waterline_len;
    /*
     * Post-advance OOB check is intentionally omitted: the advance-guard above
     * already establishes offset + waterline_len <= part_size (proven by
     * conjunction of the overflow check and the remainder check), so the
     * advance cannot push us past the partition. Keeping it would be dead code.
     */
    return true;
}

/*
 * Read status / priority / stack fields of the faulting task's LosTaskCB
 * located at pos. On any read failure the placeholders stay in place.
 */
static void ReadCrashTaskFields(uint32_t base, uint32_t part_size, uint32_t pos, syserr_info_t* out)
{
    uint16_t status;
    uint16_t priority;

    if (!ReadCrashFlash(base, part_size, pos + BBOX_TASK_CB_OFF_STATUS, &status, sizeof(status)) ||
        !ReadCrashFlash(
            base, part_size, pos + BBOX_TASK_CB_OFF_STATUS + sizeof(uint16_t), &priority, sizeof(priority)) ||
        !ReadCrashFlash(base, part_size, pos + BBOX_TASK_CB_OFF_STACK_SIZE, &out->crash_task_stack_size,
            sizeof(out->crash_task_stack_size)) ||
        !ReadCrashFlash(
            base, part_size, pos + BBOX_TASK_CB_OFF_TOP, &out->crash_task_top, sizeof(out->crash_task_top))) {
        return;
    }
    out->crash_task_status = status;
    out->crash_task_priority = priority;
    out->crash_task_found = true;
    SYSERR_PRINT_INFO("task CB hit: taskId %u status 0x%x stackSize 0x%x top 0x%x\n", out->thrd_pid,
        out->crash_task_status, out->crash_task_stack_size, out->crash_task_top);
}

/*
 * The LosTaskCB array is written last and unconditionally by the chip side
 * (crashinfo_save), so it is on flash even on the 4KB overflow path where
 * group_size[] is all zeros and taskinfo has to be walked by hand. Only the
 * element size is unpublished in that path.
 *
 * The kernel keeps g_taskCBArray indexed by taskId, so slot i must carry
 * taskId i. That invariant is used to verify the element size before any
 * field is reported: a wrong size makes the probe fail and the block is
 * simply skipped, leaving the caller's placeholders in place.
 */
static void ReadCrashTaskCb(uint32_t base, uint32_t part_size, uint32_t cb_offset, syserr_info_t* out)
{
    uint32_t cb_size = out->task_cb_size;
    uint32_t slot;
    uint32_t pos;
    uint32_t id;

    if ((out->task_num == 0) || (cb_offset >= part_size)) {
        return;
    }
    if (cb_size == 0) {
        cb_size = BBOX_TASK_CB_SIZE;
    }
    /* Verify the layout on a few slots before trusting the strides. */
    for (slot = 0; (slot < out->task_num) && (slot < 6); slot++) {
        if ((slot > (UINT32_MAX / cb_size)) || ((cb_offset + slot * cb_size) > (part_size - BBOX_TASK_CB_SIZE))) {
            SYSERR_PRINT_INFO("task CB array truncated before slot %u\n", slot);
            return;
        }
        if (!ReadCrashFlash(base, part_size, cb_offset + slot * cb_size + BBOX_TASK_CB_OFF_TASK_ID, &id, sizeof(id))) {
            return;
        }
        if (id != slot) {
            SYSERR_PRINT_INFO("task CB layout check failed: slot %u carries taskId %u, skip\n", slot, id);
            return;
        }
    }

    out->task_cb_bytes = out->task_num * cb_size;
    /* The faulting task is addressable directly: index == taskId. */
    if (out->thrd_pid >= out->task_num) {
        SYSERR_PRINT_INFO("faulting taskId %u outside %u saved CB slots\n", out->thrd_pid, out->task_num);
        return;
    }
    pos = cb_offset + out->thrd_pid * cb_size;
    if (!ReadCrashFlash(base, part_size, pos + BBOX_TASK_CB_OFF_TASK_ID, &id, sizeof(id))) {
        return;
    }
    if (id != out->thrd_pid) {
        SYSERR_PRINT_INFO("faulting taskId %u not found in CB slot %u (got %u)\n", out->thrd_pid, out->thrd_pid, id);
        return;
    }
    ReadCrashTaskFields(base, part_size, pos, out);
}

/*
 * Walk the self-describing taskinfo block:
 *   |4B cnt| then per task: |4B semid|4B name_len|name, name_len + 1 bytes|
 * Runs whenever the block is known to exist. When group_size[5] is not
 * available (4KB overflow path) the block is still on flash and self
 * describing, so walk it with the partition end as the safety limit -
 * the declared count is the exact boundary.
 */
static void ReadCrashTaskList(
    uint32_t base, uint32_t part_size, uint32_t offset, syserr_info_t* out, uint32_t* cb_offset)
{
    uint32_t declared;
    uint32_t walk = offset + sizeof(uint32_t);
    uint32_t limit;
    uint32_t i;

    if ((out->task_info_size <= sizeof(uint32_t)) && !((out->task_info_size == 0) && (out->task_num != 0))) {
        return;
    }
    /*
     * limit must be in the SAME frame as walk (relative to partition
     * start, not absolute flash address). Previously it mixed walk in
     * [0, part_size) with limit = base + part_size (~0x3FC000), making
     * every walk + name_len + 1 > limit check trivially false.
     */
    if (out->task_info_size > sizeof(uint32_t)) {
        /* group_size[5] path: limit is offset + task_info_size, but still
         * clamp to partition end in case task_info_size itself is garbage. */
        uint32_t end = (offset > UINT32_MAX - out->task_info_size) ? part_size : (offset + out->task_info_size);
        limit = (end < part_size) ? end : part_size;
    } else {
        limit = part_size; /* all-zero path: walk until partition end */
    }
    if (!ReadCrashFlash(base, part_size, offset, &declared, sizeof(uint32_t))) {
        return;
    }
    if (declared > BBOX_CRASH_TASK_LIST_MAX) {
        SYSERR_PRINT_INFO("task list truncated: %u declared, keeping %u\n", declared, BBOX_CRASH_TASK_LIST_MAX);
        declared = BBOX_CRASH_TASK_LIST_MAX;
    }
    for (i = 0; i < declared; i++) {
        uint32_t semid;
        uint32_t name_len;
        if ((walk + (2 * sizeof(uint32_t))) > limit) {
            break;
        }
        if (!ReadCrashFlash(base, part_size, walk, &semid, sizeof(uint32_t))) {
            break;
        }
        walk += sizeof(uint32_t);
        if (!ReadCrashFlash(base, part_size, walk, &name_len, sizeof(uint32_t))) {
            break;
        }
        walk += sizeof(uint32_t);
        if ((name_len >= BBOX_CRASH_TASK_NAME_MAX) || ((walk + name_len + 1) > limit)) {
            break;
        }
        out->task_list[i].semid = semid;
        if ((name_len != 0) && (!ReadCrashFlash(base, part_size, walk, out->task_list[i].name, name_len))) {
            break;
        }
        out->task_list[i].name[name_len] = '\0';
        walk += name_len + 1;
        out->task_list_cnt++;
    }
    /* walk equals the CB array start only if every entry was walked. */
    if (i == declared) {
        *cb_offset = walk;
    }
}

/*
 * Crash-time mem pool snapshot: right after the LosTaskCB array
 * (written last by crashinfo_save). Locating it needs both cb_offset
 * and task_cb_bytes. On the 4KB overflow path cb_offset is 0, so
 * mem_valid stays false and the caller falls back to the runtime snapshot.
 */
static void ReadCrashMemSnapshot(uint32_t base, uint32_t part_size, uint32_t cb_offset, syserr_info_t* out)
{
    uint32_t mem_offset;
    uint32_t mem_words[BBOX_CRASH_MEM_WORDS];
    uint32_t words;
    uint32_t mi;
    bool ok = true;

    if ((cb_offset == 0) || (out->task_cb_bytes == 0)) {
        return;
    }
    mem_offset = cb_offset + out->task_cb_bytes;
    words = out->mem_status_size / sizeof(uint32_t);
    if (words > BBOX_CRASH_MEM_WORDS) {
        words = BBOX_CRASH_MEM_WORDS;
    }
    if (words >= 5) { /* at least 5 valid fields to be meaningful */
        for (mi = 0; mi < words; mi++) {
            if (!ReadCrashFlash(
                    base, part_size, mem_offset + mi * sizeof(uint32_t), &mem_words[mi], sizeof(uint32_t))) {
                ok = false;
                break;
            }
        }
        if (ok) {
            /*
             * Sanity check: in the old layout (no mem snapshot) this
             * area is erased flash 0xFFFFFFFF; all-FF means no valid
             * snapshot, keep mem_valid false for the runtime fallback.
             */
            if ((mem_words[0] != 0xFFFFFFFFU) && (mem_words[1] != 0xFFFFFFFFU)) {
                out->mem_total_used = mem_words[0];
                out->mem_total_free = mem_words[1];
                out->mem_max_free_node = mem_words[2];
                out->mem_used_node_num = mem_words[3];
                out->mem_free_node_num = mem_words[4];
                out->mem_usage_waterline = (words >= 6) ? mem_words[5] : 0;
                out->mem_valid = true;
                SYSERR_PRINT_INFO("crash-time mem snapshot in use: used %u, free %u\n",
                    out->mem_total_used, out->mem_total_free);
            }
        }
    }
}

/*
 * Parse the crash partition step by step and fill out. Every stage returns
 * false on the first inconsistency, leaving the already parsed fields in
 * place for the caller's diagnostics.
 */
static int ReadCrashInfo(syserr_info_t* out)
{
    partition_information_t part;
    errcode_t ret;
    uint32_t base;
    uint32_t part_size;
    uint32_t offset = 0;
    uint32_t cb_offset = 0; /* end of taskinfo = start of the LosTaskCB array */

    if (out == NULL) {
        return -1;
    }
    (void)memset_s(out, sizeof(*out), 0, sizeof(*out));

    /* The validity flag is owned by the chip side, ask it instead of hardcoding. */
    if (!crashinfo_status_get()) {
        SYSERR_PRINT_INFO("no crash info in flash!\n");
        return -1;
    }
    ret = uapi_partition_get_info(PARTITION_CRASH_INFO, &part);
    if (ret != ERRCODE_SUCC) {
        SYSERR_PRINT_ERR("crash info partition not found! ret 0x%x\n", ret);
        return -1;
    }
    base = part.part_info.addr_info.addr;
    part_size = part.part_info.addr_info.size;
    SYSERR_PRINT_INFO("crash partition addr 0x%x, size 0x%x\n", base, part_size);

    if (!ReadCrashHeader(base, part_size, &offset, out) || !ReadCrashTaskName(base, part_size, &offset, out)) {
        return -1;
    }

    /*
     * SDK bug workaround, confirmed on board: crashinfo_size_check()
     * returns early on the "No Space to Save the whole Crash Info" path,
     * so crashinfo_save() writes group_size[] as all zeros. Every core
     * field still sits at a fixed offset, so the walk above already
     * advanced correctly; only the water line LENGTH is missing. Ask the
     * running kernel for it, the same trick crashinfo_dump() uses, and let
     * the task list walker below run to the partition end. Only the raw
     * LosTaskCB array stays unparsed.
     */
    if (out->group_size[0] == 0) {
        uint32_t wl_addr, wl_len;
        OsTaskWaterLineArrayGet(&wl_addr, &wl_len);
        out->waterline_len = wl_len;
        SYSERR_PRINT_INFO("group_size[] all zero (SDK 4KB overflow path), waterline_len %u\n", wl_len);
    }

    if (!ReadCrashExcInfo(base, part_size, &offset, out) || !ReadCrashExcContext(base, part_size, &offset, out) ||
        !ReadCrashBacktrace(base, part_size, &offset, out)) {
        return -1;
    }
    if (!ReadCrashFlash(base, part_size, offset, &out->task_num, sizeof(uint32_t))) {
        return -1;
    }
    offset += sizeof(uint32_t);

    if (!ReadCrashWaterline(base, part_size, &offset, out)) {
        return -1;
    }
    ReadCrashTaskList(base, part_size, offset, out, &cb_offset);
    if (cb_offset != 0) {
        ReadCrashTaskCb(base, part_size, cb_offset, out);
    }
    ReadCrashMemSnapshot(base, part_size, cb_offset, out);

    out->valid = true;
    return 0;
}

/*
 * Runtime memory pool snapshot taken after reboot, not the crash time state.
 * Used as a fallback when the crash partition carries no pool snapshot.
 */
static bool ReadMemPoolStatus(bbox_mem_pool_status_t* status)
{
    if (status == NULL) {
        return false;
    }
    (void)memset_s(status, sizeof(*status), 0, sizeof(*status));
    if (LOS_MemInfoGet((void*)g_intheap_begin, status) != 0) {
        return false;
    }
    return true;
}

const char* syserr_phase_name(uint16_t phase)
{
    switch (phase) {
        case 0:
            return "Init";
        case 1:
            return "Task";
        case 2:
            return "Irq";
        case 3:
            return "Exc";
        default:
            return "Unknown";
    }
}

/*
 * mcause based event mapping, aligned with hi3861v100 GetEvent()/GetErrorDesc()
 * (eid based). RISC-V mcause: bit31 set = interrupt, low bits = code.
 * Codes follow IRQ_ID_* in middleware/chips/ws63/exception/exception.h.
 */
static const char* GetEventByMcause(uint32_t mcause)
{
    if ((mcause & BBOX_MCAUSE_IRQ_FLAG) != 0) {
        if ((mcause & BBOX_MCAUSE_CODE_MASK) == BBOX_MCAUSE_NMI_CODE) {
            return EVENT_SYS_WATCHDOG;
        }
        return EVENT_PANIC;
    }
    return EVENT_PANIC;
}

/*
 * hi3861v100 maps reset causes (eid) to SYSREBOOT / POWEROFF / SYSWATCHDOG.
 * The ws63 crash partition carries no reset cause, so use this boot's cause
 * to fill the event when the partition holds no valid exception type.
 * Returns NULL to keep the mcause-based verdict.
 */
static const char* GetEventByBootCause(uint32_t cause)
{
    switch (cause) {
        case REBOOT_CAUSE_POWER_ON:
            return EVENT_POWEROFF;
        case REBOOT_CAUSE_APPLICATION_SYSRESETREQ:
            return EVENT_SYSREBOOT;
        case REBOOT_CAUSE_APPLICATION_WATCHDOG:
        case REBOOT_CAUSE_APPLICATION_WDT_FRST:
        case REBOOT_CAUSE_APPLICATION_CHIP_WDT:
            return EVENT_SYS_WATCHDOG;
        default:
            return NULL;
    }
}

/*
 * Reset cause recorded for the CURRENT boot.
 *
 * reboot_get_reset_reason() returns hal_reboot.c::g_reset_cause, which is only
 * ever assigned by system_boot_status_init(). That function is reached solely
 * from show_reboot_info(), and nothing in this SDK calls it, so g_reset_cause
 * stays at REBOOT_CAUSE_UNKNOWN (0x0) on every boot - confirmed on board: the
 * log printed "bootCause: 0x0 (OTHER)" while the chip itself reported
 * "Reboot core:2 cause 0x2004".
 *
 * The crash path does persist the cause before resetting:
 * cpu_utils_reset_chip_with_log() -> cpu_utils_set_system_status_by_cause()
 * -> set_cpu_utils_reset_cause(), stored in the preserved (non power-off) RAM
 * block that survives the reset. Read that first, and fall back to the HAL
 * accessor for the rare boot where the preserved block holds no cause.
 */
static uint32_t GetBootCause(void)
{
    uint32_t cause = (uint32_t)get_cpu_utils_reset_cause();

    if (cause == (uint32_t)REBOOT_CAUSE_UNKNOWN) {
        cause = (uint32_t)reboot_get_reset_reason();
    }
    return cause;
}

static const char* GetRebootCauseName(uint32_t cause)
{
    switch (cause) {
        case REBOOT_CAUSE_POWER_ON:
            return "POWER_ON";
        case REBOOT_CAUSE_APPLICATION_SYSRESETREQ:
            return "APP_SYSRESETREQ";
        case REBOOT_CAUSE_APPLICATION_WATCHDOG:
            return "APP_WATCHDOG";
        case REBOOT_CAUSE_APPLICATION_PANIC:
            return "APP_PANIC";
        case REBOOT_CAUSE_APPLICATION_HARDFAULT:
            return "APP_HARDFAULT";
        case REBOOT_CAUSE_APPLICATION_NNMIFAULT:
            return "APP_NNMIFAULT";
        case REBOOT_CAUSE_APPLICATION_UNKNOWN_ISR:
            return "APP_UNKNOWN_ISR";
        case REBOOT_CAUSE_APPLICATION_WDT_FRST:
            return "APP_WDT_FORCE";
        case REBOOT_CAUSE_APPLICATION_CHIP_WDT:
            return "APP_CHIP_WDT";
        case REBOOT_CAUSE_APPLICATION_XIP_CTRL:
            return "APP_XIP_CTRL";
        case REBOOT_CAUSE_APPLICATION_XIP_CACHE:
            return "APP_XIP_CACHE";
        case REBOOT_CAUSE_APPLICATION_MDMA:
            return "APP_MDMA";
        case REBOOT_CAUSE_APPLICATION_SMDMA:
            return "APP_SMDMA";
        case REBOOT_CAUSE_UPG_COMPLETION:
            return "UPG_COMPLETION";
        case REBOOT_CAUSE_APPLICATION_RPC_TIMEOUT:
            return "APP_RPC_TIMEOUT";
        default:
            return "OTHER";
    }
}

/*
 * Fixed error description strings, matching hi3861v100 GetErrorDesc() output.
 * ws63 has no eid reset-cause system, so map the exception scene and the boot
 * cause to the same set of strings:
 *   - non-NMI exception: phase Irq/Exc -> "fault in interrupt", else
 *     "fault in task"
 *   - NMI/watchdog: phase Irq/Exc -> "watch dog fault in interrupt", else
 *     "watch dog fault in task"
 *   - empty scene (no exception trace): bootCause=POWER_ON ->
 *     "Power down or hard reboot", SYSRESETREQ -> "soft reboot", watchdog
 *     class (APP_WATCHDOG / WDT_FRST / CHIP_WDT) -> "watch dog fault in task"
 */
static const char* GetErrorDescFixed(const syserr_info_t* info)
{
    uint32_t mcause = info->mcause;
    bool in_isr = (info->phase == 2) || (info->phase == 3);
    bool empty_scene = (info->type == 0) && (mcause == 0) && (info->backtrace_cnt == 0) && (info->task_name[0] == '\0');
    uint32_t boot_cause;

    if (empty_scene) {
        boot_cause = GetBootCause();
        switch (boot_cause) {
            case REBOOT_CAUSE_POWER_ON:
                return "Power down or hard reboot";
            case REBOOT_CAUSE_APPLICATION_SYSRESETREQ:
                return "soft reboot";
            case REBOOT_CAUSE_APPLICATION_WATCHDOG:
            case REBOOT_CAUSE_APPLICATION_WDT_FRST:
            case REBOOT_CAUSE_APPLICATION_CHIP_WDT:
                return "watch dog fault in task";
            default:
                break;
        }
    }
    if ((mcause & BBOX_MCAUSE_IRQ_FLAG) != 0) {
        if ((mcause & BBOX_MCAUSE_CODE_MASK) == BBOX_MCAUSE_NMI_CODE) {
            return in_isr ? "watch dog fault in interrupt" : "watch dog fault in task";
        }
    }
    return in_isr ? "fault in interrupt" : "fault in task";
}

int32_t syserr_get(syserr_info_t* info)
{
    const char* event;

    if (info == NULL) {
        return -1;
    }
    if (ReadCrashInfo(info) != 0) {
        return -1;
    }

    event = GetEventByMcause(info->mcause);
    /*
     * No exception scene in the partition (no task name, no backtrace,
     * type/mcause both 0): fill the SYSREBOOT / POWEROFF / SYSWATCHDOG
     * event from this boot's cause; otherwise keep the mcause verdict so
     * a real crash is not misreported as a normal reboot.
     */
    if ((info->type == 0) && (info->mcause == 0) && (info->backtrace_cnt == 0) && (info->task_name[0] == '\0')) {
        const char* boot_event = GetEventByBootCause(GetBootCause());
        if (boot_event != NULL) {
            event = boot_event;
        }
    }
    info->event = event;
    info->error_desc = GetErrorDescFixed(info);
    info->reboot_cause = GetBootCause();
    info->reboot_cause_name = GetRebootCauseName(info->reboot_cause);
    info->mem_pool_addr = (uint32_t)(uintptr_t)g_intheap_begin;

    /* mem fallback: post-reboot runtime snapshot when no crash-time one. */
    if (!info->mem_valid) {
        bbox_mem_pool_status_t rt;
        if (ReadMemPoolStatus(&rt)) {
            info->mem_total_used = rt.total_used_size;
            info->mem_total_free = rt.total_free_size;
            info->mem_max_free_node = rt.max_free_node_size;
            info->mem_used_node_num = rt.used_node_num;
            info->mem_free_node_num = rt.free_node_num;
            info->mem_usage_waterline = rt.spare_water_line;
            info->mem_is_crash_time = false;
            info->mem_valid = true;
        }
    } else {
        info->mem_is_crash_time = true;
    }

    return 0;
}

void syserr_clr(void)
{
    crashinfo_clr();
}
