# ws63 blackbox 故障记录组件使用说明（blackbox_syserr.c）

本目录是 OpenHarmony **blackbox_lite** 框架（`base/hiviewdfx/blackbox_lite`）
在 ws63v100 上的使能代码：死机时把故障现场写入专用 flash 分区，重启后自动
恢复成 `/kernel_fault.log`，并配套 PC 端离线解析工具链。
`blackbox_syserr.c` 是其中的**分区记录解析层**——要读取"当时记了什么"，用的就是它。

## 组件组成

| 文件 | 职责 | 是否恒编译 |
|---|---|---|
| `syserr.h` | 对外接口：`syserr_get()` / `syserr_clr()`；flash 记录布局（`syserr_info_t`、签名常量、编译期尺寸守卫） | 是 |
| `blackbox_syserr.c` | 解析层：校验片上标志 + CRC16，按组遍历记录填充 `syserr_info_t`，映射 event / errorDesc / 重启原因 | 是 |
| `blackbox_adapter_impl.c` | blackbox_lite "system module" 适配层：`SystemModuleGetLastLogInfo` / `SystemModuleSaveLastLog` / `SystemModuleDump` / `SystemModuleReset`，组装七段式故障日志 | 是 |
| `test/blackbox_shell.c` | 验证 shell：`crash` / `log` / `clear` / `raw` / `dump` / `xdump` | 仅 `BBOX_SHELL_ENABLE=ON` |
| `middleware/chips/ws63/exception/exception_riscv.c` | 片上采集：异常处理入口调用 `crashinfo_save()` 写分区（**提交标志最后写**） | 是（chip 中间件） |
| `build/config/target_config/ws63/crash_info.py` | PC 端分区记录离线解析（v1/v2） | 工具 |
| `build/config/target_config/ws63/xdump2bin.py` | PC 端辅助：从 `xdump` 串口日志重建分区镜像 | 工具 |

## 工作流程

```text
死机 ──► 异常处理入口（exception_riscv.c）
              └─ crashinfo_save()：擦除 0x11 分区，写入记录，
                 最后写签名 sig_s 作为"记录完整"提交标志
        自动重启
开机 ──► blackbox_lite 框架
              └─ SystemModuleGetLastLogInfo()：syserr_get() 校验
                 sig_s("CRB1") + CRC16 并解析记录
              └─ SystemModuleSaveLastLog()：组装七段日志写入
                 /kernel_fault.log，随后 syserr_clr()（sig_s 清 0）
        在线：log / clear / dump / xdump shell 命令
        离线：xdump ─► xdump2bin.py ─► crash_info.py
```

flash 记录布局（version 2）：

```text
| sig_s "CRB1"(4B，最后写) | version | group_cnt | group_size[10] |
| data_len | 任务名 | 异常信息 | 寄存器现场(36×u32) | 回溯区 |
| 水线数组 | 存活任务清单 | 死机任务 CB(瘦身) | mem 快照 |
| crc16 | sig_e "1BRC" |
```

`group_size[i]` 为各组字节长度；CRC16-CCITT（init 0）覆盖整条记录。若 4KB
分区溢出，保存路径降级为"最小记录"并写 `group_size[]` 全零——解析层仍能恢复
现场（水线长度改在开机时从存活内核读取，崩溃前后固件相同，长度一致）。

## 编译配置

| 开关 | 位置 | 作用 |
|---|---|---|
| `CONFIG_SUPPORT_CRASHINFO_SAVE_TO_FLASH=y` | `build/config/target_config/ws63/menuconfig/acore/ws63_liteos_app.config` | 使能片上 `crashinfo_save()`。关闭时解析层链接到内联空实现，优雅降级为"无故障信息"（如 XTS 门禁变体）。 |
| `BBOX_SHELL_ENABLE` | `ws63_liteos_application/CMakeLists.txt`（默认 `OFF`） | 编译 `test/blackbox_shell.c`。仅验证用；shell 占用调试串口 RX 回调，与 AT 输入互斥。发布版保持 OFF。 |
| `-fno-omit-frame-pointer` | 同 CMakeLists（`COMPONENT_CCFLAGS`） | 保留帧指针，死机日志含 fp 精确回溯链；不开则只剩栈扫描兜底（可能含重复帧）。 |
| `BBOX_LOG_VERSION` | 同 CMakeLists（自动生成） | 日志 `Ver:` 行 = `SDK_VERSION + git 短 hash`（读自 `target_config.py`，`git rev-parse` 取 HEAD）。注意：只反映已提交的 HEAD，不含工作区未提交改动。 |

分区要求：一块专用 4KB 扇区存故障记录（默认布局为分区 id `0x11`，
`0x3FB000 + 0x1000`，见 `param_sector.json`）。每次死机保存前整片擦除，
记录需跨重启保留。

## 对外接口（syserr.h）

```c
/* 读故障分区：校验 sig_s + CRC16，解析全部数据组。
 * 成功返回 0 并填充 info；无有效记录或校验失败返回 -1。
 * 已转存记录（sig_s == 0）同样返回 -1：片上标志开机转存时已被消费，
 * 但数据区保留到下次死机才擦——离线的 crash_info.py 仍可解析此类记录。 */
int32_t syserr_get(syserr_info_t* info);

/* 日志保存完成后清除片上故障标志（sig_s 清 0）。 */
void syserr_clr(void);
```

典型用法——在自有代码里直接读上一次死机现场（不经过框架日志文件）：

```c
#include "syserr.h"

syserr_info_t info;
if (syserr_get(&info) == 0) {
    /* info.task_name / info.mepc / info.mcause / info.mtval ... */
    for (uint32_t i = 0; i < info.backtrace_cnt; i++) {
        /* info.backtrace_addr[i]＝栈地址，.backtrace_content[i]＝内容 */
    }
    /* info.crash_task_found + crash_task_status/stack_size/top：
       从 flash 上 LosTaskCB 数组恢复的死机任务信息（v2 瘦身块） */
}
```

`syserr_info_t` 关键字段：`task_name`、`phase/type/fault_addr/thrd_pid`、
寄存器组（`mepc/ra/sp/mcause/ccause/mtval/a[]/s[]/t[]`）、
`backtrace_cnt + backtrace_addr/content`（回溯）、`waterline[]`（栈水线）、
`task_list[]`（存活任务：`semid + name`）、`crash_task_*`（死机任务 CB）、
`mem_*`（死机时刻堆快照：`mem_total_used / mem_total_free / mem_is_crash_time`）、
`group_cnt/group_size[]`。

常规使用**不需要**手工调用：每次开机 blackbox_lite 框架依次驱动
`SystemModuleGetLastLogInfo` → `SystemModuleSaveLastLog`，内部即走
`syserr_get()`，写 `/kernel_fault.log`（七段：fault / exc / reg / mem /
task / track / call stack），最后 `syserr_clr()`。

## 调试 shell（BBOX_SHELL_ENABLE=ON）

| 命令 | 行为 |
|---|---|
| `crash` | 人为触发 store/AMO 访存异常（测试入口） |
| `log` | 打印当前 `/kernel_fault.log` |
| `clear` | 删除日志文件并清故障标志，准备新一轮测试 |
| `raw` | 打印分区头 16 个字（`w[0]` 即 sig_s 状态：`0x43524231` 未消费 / `0x0` 已消费 / `0xFFFFFFFF` 擦除态） |
| `dump` | 内核侧 `crashinfo_dump()` 输出分区记录 |
| `xdump` | 整片 4KB 分区按 256 行 `DUMPxxxx <hex>` 导出（离线链输入） |

死机后自动重启、日志保存一次；**抓 `xdump` 要在触发下一次死机之前**（每次保存先整片擦除）。

## 离线解析

```bash
# 1) 把包含 xdump 输出的串口会话完整保存为 txt，然后：
python xdump2bin.py 完整日志.txt out.bin
# 2) 解析重建出的分区镜像：
python crash_info.py out.bin out.txt
```

`crash_info.py` 自动识别 v1/v2；已转存记录同样解析（输出带 `(transferred)`
标注）；头部脏数据或 CRC 失败直接 exit 1 拒绝。输出含七段式故障日志与
`ALIVE TASK LIST`。call stack 地址需配对当轮构建的 ELF 符号化，例如
`riscv32-linux-addr2line -e ws63-liteos-app.elf 0x255356` →
`BBoxShellCrash (blackbox_shell.c:199)`。

## 注意事项与已知限制

- 提交模型：`sig_s` **最后写**（记录要么完整要么无效）；与 hi3861 一次性
  下刷不同，但沿用其"头尾签名 + CRC"设计。保存过程中再死机会同时丢失新旧
  记录（单分区设计的固有时序，属设计限制）。
- 读取全程越界检查（`ReadCrashFlash`）：脏分区不会把相邻 0x10 分区的数据
  拼成"格式完美"的日志。
- 瘦身任务块用到的 `LosTaskCB` 偏移由 5 条编译期断言钉住；内核布局变化直接
  编译失败，不会产出错误数据。
- 水线长度与任务清单长度开机时从存活内核读取——溢出路径写的
  `group_size[]` 是全零，flash 里取不回来。
- 开机转存一次性：消费后 `sig_s = 0`，不再重复转存（设计如此；下次死机
  覆盖分区）。

## 验证快速上手

1. 以 `CONFIG_SUPPORT_CRASHINFO_SAVE_TO_FLASH=y` 编译（调试验证加
   `BBOX_SHELL_ENABLE`），烧录后等待 `bbox shell ready`。
2. `clear` → `crash` → 设备自动重启 →
   `bbox: Info: fault log saved, crash flag cleared`。
3. `log` 检查七段齐全；`raw` 看 `w[0] == 0`（已消费）；`dump` 应为
   `Crash info nil`。
4. `xdump` 导出后走上述离线解析链。
