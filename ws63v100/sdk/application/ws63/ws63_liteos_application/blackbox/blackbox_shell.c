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

/*
 * blackbox 调试 shell（可选组件，默认不编译）。
 *
 * 用途：开发/验证阶段在调试串口上验证崩溃日志落盘链路。命令无参数：
 *   ? | help  打印命令说明
 *   crash    向非法地址写入，触发 store access fault
 *   log      完整读取 /kernel_fault.log 并打印（只读，不删除文件）
 *   clear    删除 /kernel_fault.log 并清除崩溃分区标志（调试用，恢复干净现场）
 *   raw      打印崩溃分区头 16 个字（诊断 magic/data_len 实际内容）
 *   dump     调用内核 crashinfo_dump() 解析崩溃分区
 *
 * 启用方式：CMakeLists 的 PRIVATE_DEFINES 中加入 BBOX_SHELL_ENABLE。
 * 注意：shell 会注册调试串口(UART0)的接收回调并覆盖既有回调，与调试串口上的
 * AT 命令输入互斥。生产/发布形态建议不启用本组件，取日志走 AT 通道——参考
 * hi3861v100 的做法（AT+HIDUMPER，见其 components/at/src/hidumper_adapter_impl.c），
 * 3861 无串口 shell。
 */

#include "blackbox.h"

#ifdef BBOX_SHELL_ENABLE

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>

#include "blackbox_adapter.h"
#include "cmsis_os2.h"
#include "debug_print.h"
#include "exception.h"
#include "littlefs_adapt.h"
#include "ohos_init.h"
#include "partition.h"
#include "sfc.h"
#include "syserr.h"
#include "uart.h"

#define BBOX_SHELL_LINE_MAX       32
#define BBOX_SHELL_RX_BUF_SIZE    64
#define BBOX_SHELL_POLL_MS        20
#define BBOX_SHELL_PRINT_CHUNK    128

/* osDelay 以 tick 计数：按当前 tick 频率把毫秒换算成 tick（与框架
 * WaitForLogRootDir 的换算方式一致），不隐含 100Hz 假设 */
#define BBOX_MS_TO_TICKS(ms)      (((uint32_t)(ms) * osKernelGetTickFreq()) / 1000U)

static volatile uint8_t g_bbox_rx_buf[BBOX_SHELL_RX_BUF_SIZE];
static volatile uint32_t g_bbox_rx_head;
static volatile uint32_t g_bbox_rx_tail;
static char g_bbox_line[BBOX_SHELL_LINE_MAX];
static uint32_t g_bbox_line_len;

static void BBoxShellRxCallback(const void *buffer, uint16_t length, bool error)
{
    const uint8_t *data = (const uint8_t *)buffer;
    uint16_t i;

    if ((data == NULL) || error) {
        return;
    }
    for (i = 0; i < length; i++) {
        uint32_t next = (g_bbox_rx_head + 1) % BBOX_SHELL_RX_BUF_SIZE;
        if (next != g_bbox_rx_tail) {
            g_bbox_rx_buf[g_bbox_rx_head] = data[i];
            g_bbox_rx_head = next;
        }
        /* 本地回显，方便确认输入 */
        (void)uapi_uart_write(SW_DEBUG_UART_BUS, &data[i], 1, 0);
    }
}

static void BBoxShellHelp(void)
{
    PRINT("\r\nbbox shell commands:\r\n"
          "  ? | help : show this help\r\n"
          "  crash    : trigger a store fault to verify crash log saving\r\n"
          "  log      : dump crash log to uart (read-only, file is kept)\r\n"
          "  clear    : delete crash log file and clear the crash flag (debug)\r\n"
          "  raw      : print first 16 words of the crash partition\r\n"
          "  dump     : kernel-side crashinfo_dump() of the crash partition\r\n");
}

/* 诊断：直接打印崩溃分区头 16 个字，看 magic/data_len 实际内容 */
static void BBoxShellDumpRaw(void)
{
    partition_information_t part = {0};
    uint32_t words[16] = {0};
    uint32_t i;

    if (uapi_partition_get_info(PARTITION_CRASH_INFO, &part) != ERRCODE_SUCC) {
        PRINT("bbox: raw: partition get failed\r\n");
        return;
    }
    PRINT("bbox: raw: crash part addr 0x%x size 0x%x\r\n",
        part.part_info.addr_info.addr, part.part_info.addr_info.size);
    if (uapi_sfc_reg_read(part.part_info.addr_info.addr, (uint8_t *)words, sizeof(words)) != ERRCODE_SUCC) {
        PRINT("bbox: raw: flash read failed\r\n");
        return;
    }
    for (i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
        PRINT("bbox: raw: w[%u] = 0x%08x\r\n", i, words[i]);
    }
}

static void BBoxShellCrash(void)
{
    PRINT("bbox: trigger store fault now\r\n");
    (void)osDelay(BBOX_MS_TO_TICKS(200)); /* 200ms，等待串口输出完成 */
    *(volatile unsigned int *)(unsigned long)0x10 = 0x12345678;
}

/*
 * 只读打印 /kernel_fault.log：对齐 hi3861 DumpFaultLog 的行为——读完不删，
 * 文件保留到下一次崩溃覆盖；转存去重由崩溃分区标志保证，不靠删文件。
 */
static void BBoxShellDumpLog(void)
{
    const char *path = GetFaultLogPath();
    char *buf = NULL;
    unsigned int size = 0;
    unsigned int total = 0;
    unsigned int offset;
    int fd;
    int ret;

    if ((path == NULL) || (fs_adapt_stat(path, &size) != 0) || (size == 0)) {
        PRINT("bbox: no crash log found\r\n");
        return;
    }
    PRINT("bbox: crash log size %u bytes\r\n", size);
    buf = (char *)malloc(size + 1);
    if (buf == NULL) {
        PRINT("bbox: malloc %u bytes failed\r\n", size);
        return;
    }
    fd = fs_adapt_open(path, O_RDONLY);
    if (fd < 0) {
        PRINT("bbox: open %s failed\r\n", path);
        free(buf);
        return;
    }
    while (total < size) {
        ret = fs_adapt_read(fd, buf + total, size - total);
        if (ret <= 0) {
            break;
        }
        total += (unsigned int)ret;
    }
    (void)fs_adapt_close(fd);
    buf[total] = '\0';

    if (total == 0) {
        PRINT("bbox: read crash log failed\r\n");
    } else {
        PRINT("===== crash log begin =====\r\n");
        for (offset = 0; offset < total; offset += BBOX_SHELL_PRINT_CHUNK) {
            unsigned int chunk = total - offset;
            if (chunk > BBOX_SHELL_PRINT_CHUNK) {
                chunk = BBOX_SHELL_PRINT_CHUNK;
            }
            (void)uapi_uart_write(SW_DEBUG_UART_BUS, (const uint8_t *)buf + offset, chunk, 0);
        }
        PRINT("\r\n===== crash log end =====\r\n");
    }
    free(buf);
}

/*
 * 清空现场（调试用）：删除 /kernel_fault.log 并清除崩溃分区标志，恢复到
 * "触发→落盘→转存"可完整演示的干净状态。log 命令保持只读不变——文件是
 * 唯一现场证据，正常流程里只被下一次崩溃覆盖，手动清空仅限调试场景。
 * syserr_clr 在未开 crashinfo 的构建里是 syserr_proto.h 的 inline 空实现，
 * 这里调用始终安全，且顺带覆盖"已死机但尚未转存"的中途状态。
 */
static void BBoxShellClearLog(void)
{
    const char *path = GetFaultLogPath();
    unsigned int size = 0;

    if (path == NULL) {
        PRINT("bbox: clear: bad log path\r\n");
        return;
    }
    if ((fs_adapt_stat(path, &size) != 0) || (size == 0)) {
        PRINT("bbox: clear: no crash log found\r\n");
    } else if (fs_adapt_delete(path) != 0) {
        PRINT("bbox: clear: delete %s failed\r\n", path);
        return;
    } else {
        PRINT("bbox: clear: %s (%u bytes) deleted\r\n", path, size);
    }
    syserr_clr();
    PRINT("bbox: clear: crash flag cleared, ready for a fresh test\r\n");
}

/*
 * 命令表。整行精确匹配才执行；未构成完整命令时，若当前缓冲是某命令的
 * 前缀（如 "cra" 之于 "crash"）则保留继续输入，否则立即丢弃——串口助手
 * 误发的内容不会卡住后续命令，逐字符输入也能正常累积。
 */
static const char *g_bbox_cmds[] = {"?", "help", "crash", "log", "clear", "raw", "dump"};

static bool BBoxIsCmdPrefix(const char *s)
{
    uint32_t i;
    size_t len = strlen(s);

    for (i = 0; i < sizeof(g_bbox_cmds) / sizeof(g_bbox_cmds[0]); i++) {
        if (strncmp(g_bbox_cmds[i], s, len) == 0) {
            return true;
        }
    }
    return false;
}

static bool BBoxShellTryExec(void)
{
    if (g_bbox_line_len == 0) {
        return false;
    }
    g_bbox_line[g_bbox_line_len] = '\0';

    if ((strcmp(g_bbox_line, "?") == 0) || (strcmp(g_bbox_line, "help") == 0)) {
        BBoxShellHelp();
    } else if (strcmp(g_bbox_line, "crash") == 0) {
        BBoxShellCrash();
    } else if (strcmp(g_bbox_line, "log") == 0) {
        BBoxShellDumpLog();
    } else if (strcmp(g_bbox_line, "clear") == 0) {
        BBoxShellClearLog();
    } else if (strcmp(g_bbox_line, "raw") == 0) {
        BBoxShellDumpRaw();
#ifdef CONFIG_SUPPORT_CRASHINFO_SAVE_TO_FLASH
    /* dump 调芯片侧 crashinfo_dump()：该符号仅存在于开启采集的构建，
     * 未开启时命令不注册（help 亦不提示），避免链接期 undefined reference */
    } else if (strcmp(g_bbox_line, "dump") == 0) {
        crashinfo_dump();
#endif
    } else {
        if (!BBoxIsCmdPrefix(g_bbox_line)) {
            g_bbox_line_len = 0; /* 非命令前缀：丢弃，避免垃圾输入占用行缓冲 */
        }
        return false;
    }

    g_bbox_line_len = 0;
    PRINT("bbox> ");
    return true;
}

static void BBoxShellTask(void *arg)
{
    (void)arg;
    (void)osDelay(BBOX_MS_TO_TICKS(1000)); /* 1s：等启动日志输出完、uart 驱动就绪 */

    /* 在任务上下文注册调试串口 rx 回调（覆盖默认回显），接收命令行输入 */
    errcode_t ret = uapi_uart_register_rx_callback(SW_DEBUG_UART_BUS,
        UART_RX_CONDITION_FULL_OR_SUFFICIENT_DATA_OR_IDLE, 1, BBoxShellRxCallback);
    PRINT("\r\nbbox shell ready, type ? or help (rx register ret=0x%x)\r\nbbox> ", ret);

    while (1) {
        while (g_bbox_rx_tail != g_bbox_rx_head) {
            char c = (char)g_bbox_rx_buf[g_bbox_rx_tail];
            g_bbox_rx_tail = (g_bbox_rx_tail + 1) % BBOX_SHELL_RX_BUF_SIZE;

            if ((c == '\r') || (c == '\n')) {
                (void)BBoxShellTryExec();
                g_bbox_line_len = 0;
                continue;
            }
            if (g_bbox_line_len < (BBOX_SHELL_LINE_MAX - 1)) {
                g_bbox_line[g_bbox_line_len++] = c;
            } else {
                g_bbox_line_len = 0; /* 超长：丢弃本行 */
                continue;
            }
            (void)BBoxShellTryExec();
        }
        (void)osDelay(BBOX_MS_TO_TICKS(BBOX_SHELL_POLL_MS));
    }
}

static void BBoxShellInit(void)
{
    /* 与 blackbox 框架同机制挂载（CORE_INIT），不侵入应用入口 main.c */
    osThreadAttr_t attr = {0};

    attr.name = "bbox_shell";
    attr.stack_size = 0x1000;
    attr.priority = osPriorityNormal;
    if (osThreadNew(BBoxShellTask, NULL, &attr) == NULL) {
        PRINT("bbox: create shell task failed\r\n");
    }
}
CORE_INIT_PRI(BBoxShellInit, 4);

#endif /* BBOX_SHELL_ENABLE */
