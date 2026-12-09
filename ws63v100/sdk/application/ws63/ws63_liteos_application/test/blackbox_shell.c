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
 * blackbox debug shell (optional component, not compiled by default).
 *
 * Purpose: exercise the crash-log pipeline on the debug UART during
 * development/verification. Commands take no arguments:
 *   ? | help  print command help
 *   crash    write to an illegal address, triggering a store access fault
 *   log      read and print the whole /kernel_fault.log (read-only, the
 *            file is kept)
 *   clear    delete /kernel_fault.log and clear the crash-partition flag
 *            (debug only, restores a clean scene)
 *   raw      print the first 16 words of the crash partition (shows the
 *            actual sig_s/data_len content)
 *   dump     invoke the kernel-side crashinfo_dump() to parse the partition
 *   xdump    print the whole crash partition as hex lines; rebuild offline
 *            with the companion xdump2bin.py and parse with crash_info.py
 *
 * Enabling: add BBOX_SHELL_ENABLE to PRIVATE_DEFINES in CMakeLists.
 * Note: the shell registers an RX callback on the debug UART (UART0) and
 * overrides the existing one, which is mutually exclusive with AT command
 * input on the same port. Keep this component disabled for production/
 * release builds and read logs over the AT channel instead - see how
 * hi3861v100 does it (AT+HIDUMPER, components/at/src/hidumper_adapter_impl.c);
 * 3861 has no serial shell.
 */

#ifdef BBOX_SHELL_ENABLE

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>

#include "blackbox.h"
#include "blackbox_adapter.h"
#include "cmsis_os2.h"
#include "exception.h"
#include "littlefs_adapt.h"
#include "ohos_init.h"
#include "uart.h"
#include "debug_print.h"
#include "partition.h"
#include "sfc.h"
#include "syserr.h"

#define BBOX_SHELL_LINE_MAX       32
#define BBOX_SHELL_RX_BUF_SIZE    64
#define BBOX_SHELL_POLL_MS        20
#define BBOX_SHELL_PRINT_CHUNK    128

/* osDelay counts in ticks: convert milliseconds using the current tick
 * frequency (same approach as the framework's WaitForLogRootDir), without
 * assuming a fixed 100 Hz tick rate */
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
        /* local echo so typed input is visible */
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
          "  dump     : kernel-side crashinfo_dump() of the crash partition\r\n"
          "  xdump    : whole crash partition as hex (offline: xdump2bin.py)\r\n");
}

/* Diagnostics: dump the first 16 words of the crash partition to show the
 * actual sig_s/data_len content */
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

/*
 * Dump the whole crash partition as "DUMP%04x <32 lowercase hex>" lines so
 * the PC side can rebuild the exact partition image from a saved serial log
 * (companion tool xdump2bin.py) and run crash_info.py offline. Works after
 * the boot-time transfer too: the transfer only clears sig_s, the data
 * region survives until the next crash erases the partition. 256 lines,
 * ~12KB of text, about one second at 115200 baud. The offset prefix lets
 * the converter validate continuity, so a torn line is detected instead of
 * silently corrupting the image.
 */
#define BBOX_DUMP_BIN_CHUNK 64
#define BBOX_DUMP_BIN_LINE  48 /* "DUMPxxxx " + 32 hex + "\r\n" + slack */
static void BBoxShellDumpBin(void)
{
    partition_information_t part = {0};
    uint8_t buf[BBOX_DUMP_BIN_CHUNK];
    char line[BBOX_DUMP_BIN_LINE];
    static const char hex_digits[] = "0123456789abcdef";
    uint32_t base;
    uint32_t size;
    uint32_t offset = 0;

    if (uapi_partition_get_info(PARTITION_CRASH_INFO, &part) != ERRCODE_SUCC) {
        PRINT("bbox: xdump: partition get failed\r\n");
        return;
    }
    base = part.part_info.addr_info.addr;
    size = part.part_info.addr_info.size;
    PRINT("bbox: xdump: crash part addr 0x%x size 0x%x, begin\r\n", base, size);
    while (offset < size) {
        uint32_t chunk = ((size - offset) > BBOX_DUMP_BIN_CHUNK) ? BBOX_DUMP_BIN_CHUNK : (size - offset);
        uint32_t line_off;
        if (uapi_sfc_reg_read(base + offset, buf, chunk) != ERRCODE_SUCC) {
            PRINT("bbox: xdump: flash read failed at offset 0x%x\r\n", offset);
            return;
        }
        for (line_off = 0; line_off < chunk; line_off += 16) {
            uint32_t n = chunk - line_off;
            uint32_t pos = 0;
            uint32_t k;
            if (n > 16) {
                n = 16;
            }
            line[pos++] = 'D';
            line[pos++] = 'U';
            line[pos++] = 'M';
            line[pos++] = 'P';
            line[pos++] = hex_digits[((offset + line_off) >> 12) & 0xF];
            line[pos++] = hex_digits[((offset + line_off) >> 8) & 0xF];
            line[pos++] = hex_digits[((offset + line_off) >> 4) & 0xF];
            line[pos++] = hex_digits[(offset + line_off) & 0xF];
            line[pos++] = ' ';
            for (k = 0; k < n; k++) {
                line[pos++] = hex_digits[buf[line_off + k] >> 4];
                line[pos++] = hex_digits[buf[line_off + k] & 0xF];
            }
            line[pos++] = '\r';
            line[pos++] = '\n';
            (void)uapi_uart_write(SW_DEBUG_UART_BUS, (const uint8_t *)line, pos, 0);
        }
        offset += chunk;
    }
    PRINT("bbox: xdump: done, %u bytes\r\n", size);
}

static void BBoxShellCrash(void)
{
    PRINT("bbox: trigger store fault now\r\n");
    (void)osDelay(BBOX_MS_TO_TICKS(200)); /* 200ms: let the UART output drain */
    *(volatile unsigned int *)(unsigned long)0x10 = 0x12345678;
}

/*
 * Read-only print of /kernel_fault.log, mirroring hi3861 DumpFaultLog:
 * read without deleting - the file stays until the next crash overwrites
 * it. Transfer dedup is guaranteed by the crash-partition flag, not by
 * deleting the file.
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
 * Clean up the scene (debug only): delete /kernel_fault.log and clear the
 * crash-partition flag, restoring the pristine state so the full
 * "trigger -> save -> transfer" flow can be demoed repeatedly. The log
 * command stays read-only - the file is the only scene evidence and is
 * normally only overwritten by the next crash; manual clearing is a
 * debug-only path. On builds without the crashinfo config syserr_clr
 * compiles to the inline no-op from syserr_proto.h, so this call is
 * always safe and also covers the "crashed but not yet transferred"
 * intermediate state.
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
 * Command table. A line executes only on an exact match; while the buffer
 * is a proper prefix of a command (e.g. "cra" for "crash") it is kept for
 * further input, otherwise it is dropped immediately - garbage sent by
 * serial tools never blocks later commands, and character-by-character
 * typing still accumulates normally.
 */
static const char *g_bbox_cmds[] = {"?", "help", "crash", "log", "clear", "raw", "dump", "xdump"};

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
    } else if (strcmp(g_bbox_line, "xdump") == 0) {
        BBoxShellDumpBin();
#ifdef CONFIG_SUPPORT_CRASHINFO_SAVE_TO_FLASH
    /* dump calls the chip-side crashinfo_dump(), a symbol that only exists
     * in builds with the capture config enabled; the command is not
     * registered otherwise (help skips it too), avoiding an undefined
     * reference at link time */
    } else if (strcmp(g_bbox_line, "dump") == 0) {
        crashinfo_dump();
#endif
    } else {
        if (!BBoxIsCmdPrefix(g_bbox_line)) {
            g_bbox_line_len = 0; /* not a command prefix: drop, keep the line buffer clean */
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
    (void)osDelay(BBOX_MS_TO_TICKS(1000)); /* 1s: let the boot log finish and the UART driver settle */

    /* register the debug UART RX callback in task context (overrides the
     * default echo) to receive command-line input */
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
                g_bbox_line_len = 0; /* line too long: drop it */
                continue;
            }
            (void)BBoxShellTryExec();
        }
        (void)osDelay(BBOX_MS_TO_TICKS(BBOX_SHELL_POLL_MS));
    }
}

static void BBoxShellInit(void)
{
    /* mounts with the same mechanism as the blackbox framework (CORE_INIT),
     * no changes to the app entry main.c */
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
