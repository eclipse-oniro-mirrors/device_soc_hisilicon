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
 */

/*-----------includes---------*/
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "blackbox.h"
#include "blackbox_adapter.h"
#include "debug_print.h"
#include "littlefs_adapt.h"
#include "non_os_reboot.h"
#include "preserve.h"
#include "securec.h"
#include "syserr.h"

/* ------------ local macroes -----------*/
#define FAULT_LOG_PATH "/kernel_fault.log"

#define SYSERR_INFO_FLAG "====fault info====\r\n"
#define EXCP_INFO_FLAG   "====exc info====\r\n"
#define REG_INFO_FLAG    "====reg info====\r\n"
#define MEMORY_INFO_FLAG "====mem info====\r\n"
#define TASK_INFO_FLAG   "====task info====\r\n"
#define TRACK_INFO_FLAG  "====track info====\r\n"
#define CALL_STACK_START "====call stack====\r\n"

/*
 * Segment buffer size. Each segment is formatted and written straight to
 * the file, so the whole log is never assembled in RAM and its length is
 * only bounded by flash. The buffer is static because the framework starts
 * SaveErrorLog via osThreadNew(..., NULL) with the default stack; a 512B
 * on-stack buffer would blow that thread's stack.
 */
#define BBOX_SEG_BUF_SIZE 512

/*
 * Log version. Injected at build time by CMakeLists.txt as
 * "<SDK version>+<git short hash>" (auto-generated, nothing to maintain),
 * in the spirit of 3861's compile-time kernel_ver. Falls back to plain
 * SDK_VERSION (target_config.py) when the injection is absent.
 */
#ifndef BBOX_LOG_VERSION
#ifdef SDK_VERSION
#define BBOX_LOG_VERSION SDK_VERSION
#else
#define BBOX_LOG_VERSION "ws63-liteos"
#endif
#endif

/*
 * Debug prints. BBOX_QUIET (release) silences them, same direction as the
 * SYSERR_PRINT_* pair in syserr.c.
 */
#ifdef BBOX_QUIET
#define BBOX_DEBUG_INFO(format, ...) \
    do {                             \
    } while (0)
#define BBOX_DEBUG_ERR(format, ...) \
    do {                            \
    } while (0)
#else
#define BBOX_DEBUG_INFO(format, ...) print_str("bbox: Info: " format, ##__VA_ARGS__)
#define BBOX_DEBUG_ERR(format, ...) \
    print_str("bbox: func: %s line: %d, Err: " format, __func__, __LINE__, ##__VA_ARGS__)
#endif

/* --------global variables----------*/
/* crash scene + event/reset-cause mapping parsed by syserr */
static syserr_info_t g_syserr;

/* first segment truncates the old log, the rest append */
static bool g_logAppend;
/* set when any segment write fails; decides whether to clear the crash flag */
static bool g_segFailed;

/* ----function definitions---------*/
static void SaveLogSegment(const char* filePath, const char* fmt, ...)
{
    static char buf[BBOX_SEG_BUF_SIZE];
    va_list args;
    int len;

    if ((filePath == NULL) || (fmt == NULL)) {
        BBOX_DEBUG_ERR("filePath: %p, fmt: %p!\n", filePath, fmt);
        g_segFailed = true;
        return;
    }

    va_start(args, fmt);
    len = vsnprintf_s(buf, sizeof(buf), sizeof(buf) - 1, fmt, args);
    va_end(args);
    if (len <= 0) {
        BBOX_DEBUG_ERR("format log segment failed!\n");
        g_segFailed = true;
        return;
    }
    if (FullWriteFile(filePath, buf, (unsigned int)len, g_logAppend ? 1 : 0) != 0) {
        g_segFailed = true;
        return;
    }
    g_logAppend = true;
}

static void SaveSysInfo(const char* filePath, const struct ErrorInfo* errInfo)
{
    if ((filePath == NULL) || (errInfo == NULL)) {
        BBOX_DEBUG_ERR("filePath: %p, errInfo: %p!\n", filePath, errInfo);
        return;
    }

    SaveLogSegment(filePath, SYSERR_INFO_FLAG ERROR_INFO_HEADER_FORMAT "Ver:%s\r\n", errInfo->event, errInfo->module,
        errInfo->errorDesc, BBOX_LOG_VERSION);
}

static void SaveExcpInfo(const char* filePath)
{
    if (filePath == NULL) {
        BBOX_DEBUG_ERR("filePath: %p!\n", filePath);
        return;
    }

    SaveLogSegment(filePath,
        EXCP_INFO_FLAG "TaskName:%s\r\n"
                       "TaskID:%d\r\n"
                       "CurTaskID:%d\r\n"
                       "StackSize:0x%x\r\n"
                       "ExcType:0x%x\r\n",
        g_syserr.task_name, g_syserr.thrd_pid, g_syserr.thrd_pid, /* single core: current task is the faulting one */
        g_syserr.crash_task_stack_size, g_syserr.type);
}

static void SaveRegInfo(const char* filePath)
{
    if (filePath == NULL) {
        BBOX_DEBUG_ERR("filePath: %p!\n", filePath);
        return;
    }

    SaveLogSegment(filePath,
        REG_INFO_FLAG "mepc:0x%x\r\nmstatus:0x%x\r\nmtval:0x%x\r\n"
                      "mcause:0x%x\r\nccause:0x%x\r\n",
        g_syserr.mepc, g_syserr.mstatus, g_syserr.mtval, g_syserr.mcause, g_syserr.ccause);
    SaveLogSegment(
        filePath, "ra:0x%x\r\nsp:0x%x\r\ngp:0x%x\r\ntp:0x%x\r\n", g_syserr.ra, g_syserr.sp, g_syserr.gp, g_syserr.tp);
    SaveLogSegment(filePath, "t0:0x%x\r\nt1:0x%x\r\nt2:0x%x\r\ns0:0x%x\r\n", g_syserr.t[0], g_syserr.t[1],
        g_syserr.t[2], g_syserr.s[0]);
    SaveLogSegment(filePath, "s1:0x%x\r\na0:0x%x\r\na1:0x%x\r\na2:0x%x\r\n", g_syserr.s[1], g_syserr.a[0],
        g_syserr.a[1], g_syserr.a[2]);
    SaveLogSegment(filePath, "a3:0x%x\r\na4:0x%x\r\na5:0x%x\r\na6:0x%x\r\n", g_syserr.a[3], g_syserr.a[4],
        g_syserr.a[5], g_syserr.a[6]);
    SaveLogSegment(filePath, "a7:0x%x\r\ns2:0x%x\r\ns3:0x%x\r\ns4:0x%x\r\n", g_syserr.a[7], g_syserr.s[2],
        g_syserr.s[3], g_syserr.s[4]);
    SaveLogSegment(filePath, "s5:0x%x\r\ns6:0x%x\r\ns7:0x%x\r\ns8:0x%x\r\n", g_syserr.s[5], g_syserr.s[6],
        g_syserr.s[7], g_syserr.s[8]);
    SaveLogSegment(filePath, "s9:0x%x\r\ns10:0x%x\r\ns11:0x%x\r\n", g_syserr.s[9], g_syserr.s[10], g_syserr.s[11]);
    SaveLogSegment(filePath, "t3:0x%x\r\nt4:0x%x\r\nt5:0x%x\r\nt6:0x%x\r\n", g_syserr.t[3], g_syserr.t[4],
        g_syserr.t[5], g_syserr.t[6]);
}

/*
 * mem segment keys match 3861. syserr_get prefers the chip-side
 * crash-time snapshot and falls back to the post-reboot runtime snapshot.
 * FailCount/PeekSize have no source on LiteOS-M, report 0.
 */
static void SaveMemInfo(const char* filePath)
{
    if (filePath == NULL) {
        BBOX_DEBUG_ERR("filePath: %p!\n", filePath);
        return;
    }

    if (!g_syserr.mem_valid) {
        SaveLogSegment(filePath,
            MEMORY_INFO_FLAG "PoolAddr:0x0\r\nPoolSize:0x0\r\nFailCount:0x0\r\n"
                             "PeekSize:0x0\r\nUsedSize:0x0\r\n");
        return;
    }

    SaveLogSegment(filePath,
        MEMORY_INFO_FLAG "PoolAddr:0x%x\r\n"
                         "PoolSize:0x%x\r\n"
                         "FailCount:0x%x\r\n"
                         "PeekSize:0x%x\r\n"
                         "UsedSize:0x%x\r\n",
        g_syserr.mem_pool_addr, g_syserr.mem_total_used + g_syserr.mem_total_free,
        0, /* FailCount: no failure counter on LiteOS-M */
        0, /* PeekSize: no peak statistic on LiteOS-M */
        g_syserr.mem_total_used);
}

/*
 * task segment matches 3861. Status/StackSize/stack range come from the
 * faulting task's LosTaskCB on flash. StackPeak is the kernel water line
 * of the faulting task, i.e. the peak USED bytes - the same semantics as
 * 3861's syserr_task_info.stack_peak (hi_crash.h, the "stack peak" field).
 * The guard rejects a water line larger than the stack (dirty flash).
 * StackIndex/RealSP are 3861-specific with no ws63 equivalent, always 0.
 */
static void SaveTaskInfo(const char* filePath)
{
    uint32_t stkSize = g_syserr.crash_task_stack_size;
    uint32_t stkTop = g_syserr.crash_task_top;
    uint32_t stkPeak = 0;
    uint32_t stkOverflow = 0;
    uint32_t stkLo = 0;
    uint32_t stkHi = 0;

    if (filePath == NULL) {
        BBOX_DEBUG_ERR("filePath: %p!\n", filePath);
        return;
    }

    if (g_syserr.crash_task_found) {
        if ((g_syserr.thrd_pid < g_syserr.waterline_cnt) && (g_syserr.waterline[g_syserr.thrd_pid] <= stkSize)) {
            stkPeak = g_syserr.waterline[g_syserr.thrd_pid];
        }
        if ((stkTop != 0) && (stkSize != 0)) {
            stkLo = stkTop;
            stkHi = stkTop + stkSize;
            if ((g_syserr.sp < stkLo) || (g_syserr.sp > stkHi)) {
                stkOverflow = 1;
            }
        }
    }

    SaveLogSegment(filePath,
        TASK_INFO_FLAG "Status:0x%x\r\n"
                       "StackIndex:0x%x\r\n"
                       "StackPeak:0x%x\r\n"
                       "StackSize:0x%x\r\n",
        g_syserr.crash_task_status, 0, /* StackIndex: 3861-specific semantics */
        stkPeak, stkSize);
    SaveLogSegment(filePath, "SP:0x%x\r\n", g_syserr.sp);
    SaveLogSegment(filePath, "Stack:0x%x to 0x%x\r\n", stkLo, stkHi);
    SaveLogSegment(filePath, "RealSP:0x%x\r\n", 0);
    SaveLogSegment(filePath, "StackOverflow:%d\r\n", stkOverflow);
}

/*
 * 3861's scheduling track comes from a closed-source subsystem; ws63 has no
 * data source. Keep the segment and table headers, report ItemCnt 0.
 */
static void SaveTrackInfo(const char* filePath)
{
    if (filePath == NULL) {
        BBOX_DEBUG_ERR("filePath: %p!\n", filePath);
        return;
    }

    SaveLogSegment(filePath,
        TRACK_INFO_FLAG "CurItem:0x0\r\n"
                        "ItemCnt:0\r\n"
                        "Index Type ID CurTime Data1 Data2\r\n");
}

/* call stack segment: dump the backtrace addresses saved in the crash partition. */
static void SaveCallBack(const char* filePath)
{
    uint32_t i;

    if (filePath == NULL) {
        BBOX_DEBUG_ERR("filePath: %p!\n", filePath);
        return;
    }

    SaveLogSegment(filePath, CALL_STACK_START);
    for (i = 0; i < g_syserr.backtrace_cnt; i++) {
        SaveLogSegment(filePath, "#%d %x\r\n", i, g_syserr.backtrace_content[i]);
    }
}

static void SaveFaultLog(const struct ErrorInfo* errInfo)
{
    if (errInfo == NULL) {
        BBOX_DEBUG_ERR("errInfo: %p!\n", errInfo);
        return;
    }

    /* first segment truncates the previous log, later segments append */
    g_logAppend = false;
    g_segFailed = false;

    SaveSysInfo(FAULT_LOG_PATH, errInfo);
    SaveExcpInfo(FAULT_LOG_PATH);
    SaveRegInfo(FAULT_LOG_PATH);
    SaveMemInfo(FAULT_LOG_PATH);
    SaveTaskInfo(FAULT_LOG_PATH);
    SaveTrackInfo(FAULT_LOG_PATH);
    SaveCallBack(FAULT_LOG_PATH);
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

int FullWriteFile(const char* filePath, const char* buf, unsigned int bufSize, int isAppend)
{
    int fd;
    int flags;
    unsigned int totalWrite = 0;

    if ((filePath == NULL) || (buf == NULL) || (bufSize == 0)) {
        BBOX_DEBUG_ERR("filePath: %p, buf: %p, bufSize: %u!\n", filePath, buf, bufSize);
        return -1;
    }

    flags = O_RDWR | O_CREAT | ((isAppend != 0) ? O_APPEND : O_TRUNC);
    fd = fs_adapt_open(filePath, flags);
    if (fd < 0) {
        BBOX_DEBUG_ERR("Create file [%s] failed, fd: %d!\n", filePath, fd);
        return -1;
    }

    while (totalWrite < bufSize) {
        int writeThisTime = fs_adapt_write(fd, buf + totalWrite, bufSize - totalWrite);
        if (writeThisTime <= 0) {
            BBOX_DEBUG_ERR(
                "Failed to write file: %s, have %u/%u, got %d\n", filePath, totalWrite, bufSize, writeThisTime);
            (void)fs_adapt_close(fd);
            return -1;
        }
        totalWrite += (unsigned int)writeThisTime;
    }
    (void)fs_adapt_sync(fd);
    (void)fs_adapt_close(fd);

    return 0;
}

char* GetFaultLogPath(void)
{
    static char path[] = FAULT_LOG_PATH;

    return path;
}

void RebootSystem(void)
{
    BBOX_DEBUG_INFO("system rebooting...\r\n");
    reboot_chip();
}

void SystemModuleDump(const char* logDir, struct ErrorInfo* info)
{
    int len;
    char* buf;

    (void)logDir;
    if (info == NULL) {
        BBOX_DEBUG_ERR("info: %p!\r\n", info);
        return;
    }

    buf = malloc(ERROR_INFO_MAX_LEN);
    if (buf == NULL) {
        BBOX_DEBUG_ERR("malloc failed!\r\n");
        return;
    }
    len = snprintf_s(buf, ERROR_INFO_MAX_LEN, ERROR_INFO_MAX_LEN - 1, ERROR_INFO_HEADER ERROR_INFO_HEADER_FORMAT,
        info->event, info->module, info->errorDesc);
    if (len <= 0) {
        BBOX_DEBUG_ERR("buf isn't enough or snprintf_s failed\r\n");
        free(buf);
        return;
    }
    (void)FullWriteFile(FAULT_LOG_PATH, buf, (unsigned int)len, 0);
    free(buf);
}

void SystemModuleReset(struct ErrorInfo* info)
{
    (void)info;
}

int SystemModuleGetLastLogInfo(struct ErrorInfo* info)
{
    const char* event;

    if (info == NULL) {
        BBOX_DEBUG_ERR("info: %p!\r\n", info);
        return -1;
    }

    if (syserr_get(&g_syserr) != 0) {
        BBOX_DEBUG_ERR("No crash dump found!\r\n");
        return -1;
    }

    event = GetEventByMcause(g_syserr.mcause);
    /*
     * No exception scene in the partition (no task name, no backtrace,
     * type/mcause both 0): fill the SYSREBOOT / POWEROFF / SYSWATCHDOG
     * event from this boot's cause; otherwise keep the mcause verdict so
     * a real crash is not misreported as a normal reboot.
     */
    if ((g_syserr.type == 0) && (g_syserr.mcause == 0) &&
        (g_syserr.backtrace_cnt == 0) && (g_syserr.task_name[0] == '\0')) {
        const char* boot_event = GetEventByBootCause(GetBootCause());
        if (boot_event != NULL) {
            event = boot_event;
        }
    }

    (void)memset_s(info, sizeof(*info), 0, sizeof(*info));
    if (strncpy_s(info->event, sizeof(info->event), event, sizeof(info->event) - 1) != EOK) {
        BBOX_DEBUG_ERR("strncpy_s event failed!\r\n");
    }
    if (strncpy_s(info->module, sizeof(info->module), MODULE_SYSTEM, sizeof(info->module) - 1) != EOK) {
        BBOX_DEBUG_ERR("strncpy_s module failed!\r\n");
    }
    if (strncpy_s(info->errorDesc, sizeof(info->errorDesc), GetErrorDescFixed(&g_syserr),
        sizeof(info->errorDesc) - 1) != EOK) {
        BBOX_DEBUG_ERR("strncpy_s errorDesc failed!\r\n");
    }

    return 0;
}

int SystemModuleSaveLastLog(const char* logDir, struct ErrorInfo* info)
{
    (void)logDir;
    if (info == NULL) {
        BBOX_DEBUG_ERR("info: %p!\r\n", info);
        return -1;
    }

    if ((!g_syserr.valid) && (syserr_get(&g_syserr) != 0)) {
        BBOX_DEBUG_ERR("No crash dump found!\r\n");
        return -1;
    }

    SaveFaultLog(info);
    if (!g_logAppend || g_segFailed) {
        /* keep the chip-side flag and retry on next boot if incomplete */
        BBOX_DEBUG_ERR("fault log NOT saved completely, crash flag kept for retry\r\n");
        return -1;
    }

    syserr_clr();
    BBOX_DEBUG_INFO("fault log saved, crash flag cleared\r\n");
    return 0;
}

