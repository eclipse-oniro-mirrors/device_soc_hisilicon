# ws63 blackbox crash-record component (`blackbox_syserr.c`)

This directory hosts the ws63v100 enablement of the OpenHarmony **blackbox_lite**
framework (`base/hiviewdfx/blackbox_lite`): it captures the fault scene of a
crash into a dedicated flash partition, restores it into `/kernel_fault.log`
after reboot, and offers an offline parse chain for PC analysis.
`blackbox_syserr.c` is the **crash-partition parse layer** — the piece you talk
to when you want to read back what was recorded.

## Component layout

| File | Role | Always built |
|---|---|---|
| `syserr.h` | Public interface: `syserr_get()` / `syserr_clr()`, on-flash record layout (`syserr_info_t`, signatures, size guards) | yes |
| `blackbox_syserr.c` | Parse layer: validates the chip-side flag + CRC16, walks the record groups, fills `syserr_info_t`, maps event / errorDesc / reset cause | yes |
| `blackbox_adapter_impl.c` | blackbox_lite "system module" adapter: `SystemModuleGetLastLogInfo` / `SystemModuleSaveLastLog` / `SystemModuleDump` / `SystemModuleReset`, writes the 7-section fault log | yes |
| `test/blackbox_shell.c` | Verification shell: `crash` / `log` / `clear` / `raw` / `dump` / `xdump` | only with `BBOX_SHELL_ENABLE=ON` |
| `middleware/chips/ws63/exception/exception_riscv.c` | Chip side: `crashinfo_save()` runs inside the exception handler and writes the record to the crash partition (commit flag written **last**) | yes (chip middleware) |
| `build/config/target_config/ws63/crash_info.py` | PC-side offline parser of the partition record (v1/v2) | tool |
| `build/config/target_config/ws63/xdump2bin.py` | PC-side helper: rebuilds the partition image from a `xdump` serial log | tool |

## How it works

```text
crash ──► exception handler (exception_riscv.c)
              └─ crashinfo_save(): erase partition 0x11, write record,
                 write signature sig_s LAST as the completion flag
        reboot
boot ──► blackbox_lite framework
              └─ SystemModuleGetLastLogInfo(): syserr_get() validates
                 sig_s("CRB1") + CRC16 and parses the record
              └─ SystemModuleSaveLastLog(): format 7 sections into
                 /kernel_fault.log, then syserr_clr() (sig_s = 0)
        online:  log/clear/dump/xdump shell commands
        offline: xdump ─► xdump2bin.py ─► crash_info.py
```

On-flash record (version 2):

```text
| sig_s "CRB1" (4B, written LAST) | version | group_cnt | group_size[10] |
| data_len | task name | exc info | exc context (36 x u32) | backtrace |
| waterline | alive task list | faulting task CB (slim) | mem snapshot |
| crc16 | sig_e "1BRC" |
```

`group_size[i]` gives the byte length of each data group; the CRC16-CCITT
(init 0) covers the whole record. If the 4 KB partition overflows, the save
path degrades to a "minimal record" and writes `group_size[]` as zeros — the
parser still recovers the context (it takes the water-line length from the
live kernel at boot, same firmware before and after the crash).

## Build configuration

| Switch | Where | Effect |
|---|---|---|
| `CONFIG_SUPPORT_CRASHINFO_SAVE_TO_FLASH=y` | `build/config/target_config/ws63/menuconfig/acore/ws63_liteos_app.config` | Enables the chip-side `crashinfo_save()` in the exception handler. Without it the parse layer links against inline no-op fallbacks and gracefully reports "no crash info" (e.g. XTS gate variant). |
| `BBOX_SHELL_ENABLE` | `ws63_liteos_application/CMakeLists.txt` (default `OFF`) | Compiles `test/blackbox_shell.c`. Verification only; the shell owns the debug-UART RX callback, mutually exclusive with AT input. Keep OFF for release. |
| `-fno-omit-frame-pointer` | same CMakeLists (`COMPONENT_CCFLAGS`) | Keeps frame pointers so the crash dump contains a precise fp-based call chain; without it only the stack-scan backtrace remains. |
| `BBOX_LOG_VERSION` | same CMakeLists (automatic) | The `Ver:` line = `SDK_VERSION + git short hash` of the source tree (read from `target_config.py`, HEAD hash via `git rev-parse`). Note: it reflects the committed HEAD, not uncommitted worktree changes. |

Partition requirement: one dedicated 4 KB sector for crash records
(partition id `0x11`, `0x3FB000 + 0x1000` in the stock layout,
`param_sector.json`). The save path erases this sector on every crash; the
record is expected to survive across reboot.

## Public API (`syserr.h`)

```c
/* Read the crash partition: verify sig_s + CRC16, parse all groups.
 * Returns 0 with info filled, or -1 when no valid record / verification fails.
 * Also returns -1 for records already transferred (sig_s == 0): the chip-side
 * flag is consumed by the boot-time save, but the data area stays readable
 * until the next crash — the offline crash_info.py parses such records too. */
int32_t syserr_get(syserr_info_t* info);

/* Clear the chip-side crash flag (sig_s = 0) once the log is fully saved. */
void syserr_clr(void);
```

Typical use — dump the last crash in your own code instead of the framework
log file:

```c
#include "syserr.h"

syserr_info_t info;
if (syserr_get(&info) == 0) {
    /* info.task_name / info.mepc / info.mcause / info.mtval ... */
    for (uint32_t i = 0; i < info.backtrace_cnt; i++) {
        /* info.backtrace_addr[i] = sp address, .backtrace_content[i] = value */
    }
    /* info.crash_task_found + crash_task_status/stack_size/top: the faulting
       task recovered from the on-flash LosTaskCB array (v2 slim block) */
}
```

Key `syserr_info_t` fields: `task_name`, `phase/type/fault_addr/thrd_pid`,
register set (`mepc/ra/sp/mcause/cause/mtval/a[]/s[]/t[]`),
`backtrace_cnt + backtrace_addr/content`, `waterline[]`,
`task_list[]` (alive tasks: `semid + name`),
`crash_task_*` (faulting task CB), `mem_*` (crash-time heap snapshot:
`mem_total_used / mem_total_free / mem_is_crash_time`), `group_cnt/group_size[]`.

Normal operation does **not** require calling this by hand: on every boot the
blackbox_lite framework drives `SystemModuleGetLastLogInfo` →
`SystemModuleSaveLastLog`, which internally use `syserr_get()` and write
`/kernel_fault.log` (7 sections: fault / exc / reg / mem / task / track /
call stack), then `syserr_clr()`.

## Debug shell (BBOX_SHELL_ENABLE=ON)

| Command | Behavior |
|---|---|
| `crash` | Triggers a store/AMO access fault on purpose (test entry) |
| `log` | Prints the current `/kernel_fault.log` |
| `clear` | Deletes the log file and clears the crash flag for a fresh test |
| `raw` | Prints the first 16 words of the crash partition (`w[0]` = sig_s state: `0x43524231` unconsumed / `0x0` consumed / `0xFFFFFFFF` erased) |
| `dump` | Kernel-side `crashinfo_dump()` of the partition |
| `xdump` | Whole 4 KB partition as 256 `DUMPxxxx <hex>` lines (offline chain input) |

After a crash: reboot is automatic; the log is saved once; grab `xdump`
**before** triggering the next crash (each save starts with a full erase).

## Offline parsing

```bash
# 1) save the serial session that contains the xdump output, then:
python xdump2bin.py full_serial_log.txt out.bin
# 2) parse the rebuilt partition image:
python crash_info.py out.bin out.txt
```

`crash_info.py` auto-detects v1/v2, parses records already transferred
(`(transferred)` mark), and exits with code 1 on dirty headers or CRC failure.
The output contains the 7-section fault log plus the `ALIVE TASK LIST`.
Symbolicate call-stack addresses against the matching build ELF, e.g.
`riscv32-linux-addr2line -e ws63-liteos-app.elf 0x255356` →
`BBoxShellCrash (blackbox_shell.c:199)`.

## Notes and limitations

- Commit model: `sig_s` is written **last** (a record is either complete or
  invalid); this differs from hi3861's one-shot flush, but mirrors its
  head/tail signature + CRC design. A crash *during* the save loses both the
  old and the new record (inherent 1-partition design).
- Reading is bounds-checked (`ReadCrashFlash`): a dirty partition cannot leak
  a "format-perfect" log from the neighbouring 0x10 partition.
- 5 compile-time asserts pin the `LosTaskCB` offsets used by the slim task
  block; kernel layout changes fail the build instead of producing garbage.
- `LosTaskCB` water-line and task-list sizes are read from the live kernel at
  boot because the overflow path stores `group_size[]` as zeros.
- The boot-time transfer is one-shot: once consumed, `sig_s = 0` and no
  re-transfer happens (by design; the next crash overwrites the partition).

## Verification quick start

1. Build with `CONFIG_SUPPORT_CRASHINFO_SAVE_TO_FLASH=y` (+ `BBOX_SHELL_ENABLE`
   for the debug shell), flash, wait for `bbox shell ready`.
2. `clear` → `crash` → device reboots automatically →
   `bbox: Info: fault log saved, crash flag cleared`.
3. `log` — check the 7 sections; `raw` — `w[0] == 0` (consumed); `dump` —
   `Crash info nil`.
4. `xdump` → offline chain above.
