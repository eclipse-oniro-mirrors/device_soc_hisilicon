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
 * Description: Lightweight prototypes of the prebuilt kernel / chip-side
 *              symbols used by the ws63 syserr layer. Declared here instead
 *              of including the kernel headers, so this module stays free
 *              of kernel header dependencies.
 */

#ifndef BBOX_WS63_SYSERR_PROTO_H
#define BBOX_WS63_SYSERR_PROTO_H

#include <stdbool.h>
#include <stdint.h>

/*
 * Chip-side crash record flag, implemented in
 * middleware/chips/ws63/exception/exception_riscv.c and only present when
 * CONFIG_SUPPORT_CRASHINFO_SAVE_TO_FLASH is enabled. Builds without the
 * config (e.g. the XTS gate variant) link against these inline no-op
 * fallbacks instead, so syserr degrades to "no crash info" gracefully.
 */
#ifdef CONFIG_SUPPORT_CRASHINFO_SAVE_TO_FLASH
extern bool crashinfo_status_get(void);
extern void crashinfo_clr(void);
#else
static inline bool crashinfo_status_get(void) { return false; }
static inline void crashinfo_clr(void) { }
#endif

/* Kernel memory pool info accessor and the internal heap base. */
extern uint32_t LOS_MemInfoGet(void* pool, void* pool_status);
extern char g_intheap_begin[];

/*
 * Prebuilt kernel helper, the same one exception_riscv.c/crashinfo_dump()
 * uses to size the water line array. Asked at runtime because the 4KB
 * overflow path of crashinfo_save() writes group_size[] as zeros, so the
 * array length is not recoverable from flash. Same firmware runs before
 * and after the crash, so the live kernel size matches what was written.
 */
extern void OsTaskWaterLineArrayGet(uint32_t* addr, uint32_t* len);

#endif /* BBOX_WS63_SYSERR_PROTO_H */
