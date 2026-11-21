/*
 * Copyright (c) 2024 HiSilicon (Shanghai) Technologies CO., LIMITED.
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
 * Description: ws63 syserr 整理层，对标 hi3861v100 的 hi_syserr 接口。
 *              从 crash 分区读取死机现场、校验有效标志、解析成结构化
 *              字段并完成事件/复位原因映射，供 blackbox 适配层以薄封装
 *              方式格式化输出。本模块是纯解析逻辑，不含日志格式化。
 */

#ifndef WS63_SYSERR_H
#define WS63_SYSERR_H

#include <stdbool.h>
#include <stdint.h>

/*
 * Crash info flash layout, kept in sync with crashinfo_save() in
 * exception_riscv.c (this SDK version):
 *   |flag|group_cnt|group_size[]|task_name_len|task_name|
 *   |ExcInfo|ExcContext|STACK_SAVE_SIZE backtrace|
 *   |task_num|waterline|taskinfo|LosTaskCB array|
 * 注：该版本不写 version / data_len / CRC，也没有独立的 mem 快照块。
 */
#define BBOX_CRASH_GROUP_CNT        10
#define BBOX_CRASH_BACKTRACE_DEPTH  10
#define BBOX_CRASH_STACK_SAVE_SIZE  (BBOX_CRASH_BACKTRACE_DEPTH * 8 + 4)
#define BBOX_CRASH_TASK_NAME_MAX    32
#define BBOX_CRASH_BACKTRACE_MAX    10
#define BBOX_CRASH_WATERLINE_MAX    40   /* stack water line words kept */
#define BBOX_CRASH_TASK_LIST_MAX    37   /* matches the kernel task CB slot count */
#define BBOX_CRASH_MEM_WORDS        6    /* 死机时刻内存池快照：与芯片侧 CRASHINFO_MEM_STATUS_WORDS 对齐 */
#define BBOX_MEM_STATUS_SIZE        (BBOX_CRASH_MEM_WORDS * 4)
/* crash 分区首字的有效标志，与芯片侧 g_crashinfo_flag（crashinfo_save 最后写入）一致 */
#define BBOX_CRASH_FLAG             0xDEADBEEFU

/*
 * LosTaskCB layout, read out of the DWARF of the built image
 * (tagTaskCB, DW_AT_byte_size 108, member locations 4/12/16/20). Written as
 * literals because user mode must not pull in kernel headers, and validated
 * against the flash copy at parse time (slot i must carry taskId i) before any
 * field is trusted.
 */
#define BBOX_TASK_CB_SIZE           108
#define BBOX_TASK_CB_OFF_STATUS     4
#define BBOX_TASK_CB_OFF_STACK_SIZE 12
#define BBOX_TASK_CB_OFF_TOP        16
#define BBOX_TASK_CB_OFF_TASK_ID    20

/*
 * mcause based event mapping, aligned with hi3861v100 GetEvent()/GetErrorDesc()
 * (eid based). RISC-V mcause: bit31 set = interrupt, low bits = code.
 * Codes follow IRQ_ID_* in middleware/chips/ws63/exception/exception.h.
 */
#define BBOX_MCAUSE_IRQ_FLAG    0x80000000U
#define BBOX_MCAUSE_CODE_MASK   0x7FFFFFFFU
#define BBOX_MCAUSE_NMI_CODE    0xCU /* IRQ_ID_NMI_INTERRUPT = 0x8000000C */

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
 * syserr 整理层输出结构：死机现场 + 事件/复位原因映射结果。
 * 字段名与适配层历史实现保持一致，便于格式化逻辑迁移。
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
    uint32_t task_cb_size;
    /* Faulting task block recovered from the LosTaskCB array on flash. */
    bool crash_task_found;
    uint32_t crash_task_status;
    uint32_t crash_task_stack_size;
    uint32_t crash_task_top;
    uint32_t crash_task_priority;
    uint32_t task_cb_bytes;
    uint32_t group_cnt;
    uint32_t group_size[BBOX_CRASH_GROUP_CNT];
    /* 死机时刻内存池快照（group_size[8]），来自芯片侧 crashinfo_save */
    uint32_t mem_status_size;
    uint32_t mem_total_used;
    uint32_t mem_total_free;
    uint32_t mem_max_free_node;
    uint32_t mem_used_node_num;
    uint32_t mem_free_node_num;
    uint32_t mem_usage_waterline;
    bool mem_valid;
    /*
     * 事件/复位原因映射产出（ws63_syserr_get 填充）。
     * mem_pool_addr 供格式化层输出 PoolAddr；mem_is_crash_time 区分
     * 死机时刻快照与重启后 runtime 兜底快照。
     */
    uint32_t mem_pool_addr;
    bool mem_is_crash_time;
    uint32_t reboot_cause;
    const char *event;
    const char *error_desc;
    const char *reboot_cause_name;
} ws63_syserr_info_t;

/*
 * 读取 crash 分区：校验 magic + CRC16，解析现场，完成事件/复位原因映射。
 * 成功返回 0 并填充 info；无有效现场或校验失败返回 -1。
 */
int32_t ws63_syserr_get(ws63_syserr_info_t *info);

/* 清除芯片侧 crash 标志（日志完整落盘后调用）。 */
void ws63_syserr_clr(void);

/* 异常相位可读名，与 hi3861v100 输出一致。 */
const char *ws63_syserr_phase_name(uint16_t phase);

#endif /* WS63_SYSERR_H */
