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

#ifndef BBOX_WS63_SYSERR_H
#define BBOX_WS63_SYSERR_H

#include <stdbool.h>
#include <stdint.h>

#define BBOX_CRASH_GROUP_CNT        10
#define BBOX_CRASH_BACKTRACE_DEPTH  32
#define BBOX_CRASH_STACK_SAVE_SIZE  (BBOX_CRASH_BACKTRACE_DEPTH * 8 + 4)
#define BBOX_CRASH_TASK_NAME_MAX    32
#define BBOX_CRASH_BACKTRACE_MAX    32
#define BBOX_CRASH_WATERLINE_MAX    40 /* stack water line words kept */
#define BBOX_CRASH_TASK_LIST_MAX    37 /* matches task CB slot count */
#define BBOX_CRASH_MEM_WORDS        6  /* crash-time mem snapshot words */
#define BBOX_MEM_STATUS_SIZE        (BBOX_CRASH_MEM_WORDS * 4)
/*
 * Structured crash record flags, written by crashinfo_save() in
 * exception_riscv.c: |sig_s("CRB1", written LAST as the completion flag)|
 * |version|group_cnt|group_size[]|data_len|data...|crc16|sig_e("1BRC")|.
 * Mirrors hi3861's sig_s/sig_e + crc_val head/tail CRC design.
 */
/*
 * Record start/end signatures, named after hi3861's sig_s/sig_e for
 * consistency. NOTE: ws63 keeps its own values ("CRB1"/"1BRC") and its own
 * commit model - sig_s is written LAST as the completion flag, while 3861
 * assembles the record in RAM and flushes it in one shot (per disassembly of
 * libsystem.a: hi_syserr_save_cmn_info_step1 / syserr_check_crc / hi_syserr_get).
 * sig_s and sig_e are NOT required to be equal here (3861 checks sig_s == sig_e
 * as part of its validation chain).
 */
#define BBOX_CRASH_SIG_S             0x43524231U /* CRASHINFO_SIG_S "CRB1" */
#define BBOX_CRASH_SIG_E        0x31425243U /* CRASHINFO_SIG_E "1BRC" */
#define BBOX_CRASH_VERSION          2U         /* CRASHINFO_VERSION this parser understands */
#define BBOX_TASK_CB_SIZE           108
#define BBOX_TASK_CB_OFF_STATUS     4
#define BBOX_TASK_CB_OFF_STACK_SIZE 12
#define BBOX_TASK_CB_OFF_TOP        16
#define BBOX_TASK_CB_OFF_TASK_ID    20
#define BBOX_MCAUSE_IRQ_FLAG        0x80000000U
#define BBOX_MCAUSE_CODE_MASK       0x7FFFFFFFU
#define BBOX_MCAUSE_NMI_CODE        0xCU /* IRQ_ID_NMI_INTERRUPT = 0x8000000C */

/*
 * Mirror of ExcInfo defined in the kernel arch header. Only the flash layout
 * matters here, so the kernel header is intentionally not included.
 */
typedef struct {
    uint16_t phase;
    uint16_t type;
    uint32_t fault_addr;
    uint32_t thrd_pid;
    uint16_t nest_cnt;
    uint16_t reserved;
    uint32_t context;
} bbox_exc_info_t;

/* Mirror of ExcContext (RISC-V, FPU disabled): 36 x uint32 = 144 bytes. */
typedef struct {
    uint32_t ccause;
    uint32_t mcause;
    uint32_t mtval;
    uint32_t gp;
    uint32_t mstatus;
    uint32_t mepc;
    uint32_t tp;
    uint32_t sp;
    uint32_t s11;
    uint32_t s10;
    uint32_t s9;
    uint32_t s8;
    uint32_t s7;
    uint32_t s6;
    uint32_t s5;
    uint32_t s4;
    uint32_t s3;
    uint32_t s2;
    uint32_t s1;
    uint32_t s0;
    uint32_t t6;
    uint32_t t5;
    uint32_t t4;
    uint32_t t3;
    uint32_t a7;
    uint32_t a6;
    uint32_t a5;
    uint32_t a4;
    uint32_t a3;
    uint32_t a2;
    uint32_t a1;
    uint32_t a0;
    uint32_t t2;
    uint32_t t1;
    uint32_t t0;
    uint32_t ra;
} bbox_exc_context_t;

/* Compile time guard: the on-flash layout must match the kernel structures. */
typedef char bbox_exc_info_size_check_t[(sizeof(bbox_exc_info_t) == 20) ? 1 : -1];
typedef char bbox_exc_context_size_check_t[(sizeof(bbox_exc_context_t) == 144) ? 1 : -1];

/* One entry of the on-flash task list written by crashinfo_taskinfo_save(). */
typedef struct {
    uint32_t semid;
    char name[BBOX_CRASH_TASK_NAME_MAX];
} bbox_task_item_t;

/*
 * Mirror of LOS_MEM_POOL_STATUS. The kernel appends uwUsageWaterLine only when
 * LOSCFG_MEM_TASK_STAT is on, so the mirror keeps one spare word: passing a
 * larger buffer is safe in both builds, passing a smaller one would overflow.
 */
typedef struct {
    uint32_t total_used_size;
    uint32_t total_free_size;
    uint32_t max_free_node_size;
    uint32_t used_node_num;
    uint32_t free_node_num;
    uint32_t spare_water_line;
} bbox_mem_pool_status_t;

/*
 * Syserr output: crash context parsed from the flash record.
 * Field names follow the legacy adapter to ease formatter reuse.
 */
typedef struct {
    bool valid;
    char task_name[BBOX_CRASH_TASK_NAME_MAX];
    uint16_t phase;
    uint16_t type;
    uint32_t fault_addr;
    uint32_t thrd_pid;
    uint16_t nest_cnt;
    uint32_t mcause;
    uint32_t ccause;
    uint32_t mtval;
    uint32_t mepc;
    uint32_t mstatus;
    uint32_t gp;
    uint32_t tp;
    uint32_t ra;
    uint32_t sp;
    uint32_t a[8];
    uint32_t s[12];
    uint32_t t[7];
    uint32_t backtrace_cnt;
    uint32_t backtrace_addr[BBOX_CRASH_BACKTRACE_MAX];
    uint32_t backtrace_content[BBOX_CRASH_BACKTRACE_MAX];
    uint32_t task_num;
    uint32_t waterline_len;
    uint32_t waterline_cnt;
    uint32_t waterline[BBOX_CRASH_WATERLINE_MAX];
    uint32_t task_info_size;
    uint32_t task_list_cnt;
    bbox_task_item_t task_list[BBOX_CRASH_TASK_LIST_MAX];
    /* Total LosTaskCB array bytes on flash (group_size[6]); the mem
     * snapshot follows the array, so this is also its offset stride. */
    uint32_t task_cb_size;
    /* Faulting task block recovered from the LosTaskCB array on flash. */
    bool crash_task_found;
    uint32_t crash_task_status;
    uint32_t crash_task_stack_size;
    uint32_t crash_task_top;
    uint32_t crash_task_priority;
    uint32_t group_cnt;
    uint32_t group_size[BBOX_CRASH_GROUP_CNT];
    /* Crash-time mem pool snapshot (see group_size[8]), from crashinfo_save. */
    uint32_t mem_status_size;
    uint32_t mem_total_used;
    uint32_t mem_total_free;
    uint32_t mem_max_free_node;
    uint32_t mem_used_node_num;
    uint32_t mem_free_node_num;
    uint32_t mem_usage_waterline;
    bool mem_valid;
    /*
     * mem_pool_addr feeds the formatter's PoolAddr output;
     * mem_is_crash_time tells crash-time snapshot from runtime fallback.
     */
    uint32_t mem_pool_addr;
    bool mem_is_crash_time;
} syserr_info_t;

/*
 * Read the crash partition: verify sig_s + CRC16, parse the context,
 * Returns 0 with info filled, or -1 when
 * there is no valid record or verification fails.
 */
int32_t syserr_get(syserr_info_t* info);

/* Clear the chip-side crash flag (after the log is fully saved). */
void syserr_clr(void);

#endif /* BBOX_WS63_SYSERR_H */

