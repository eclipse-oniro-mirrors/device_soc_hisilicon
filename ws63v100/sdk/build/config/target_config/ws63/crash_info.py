
# Copyright (c) 2026 HiSilicon (Shanghai) Technologies CO., LIMITED.
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
import struct
import sys
import os

path = sys.argv[1:]

bin_path = "./crashinfo.bin"
format_path = "./crashinfo.txt"
if len(path) >= 1:
    for i in path:
        if i.endswith("bin") and os.path.isfile(i):
            bin_path = i
        elif i.endswith("txt"):
            format_path = i
        else:
            print("invalid parameter: ", i)
txt_path = "./crashinfo_bin.txt"
ret = []

# Crash-partition record header layout, matching crashinfo_save in
# exception_riscv.c (sizes in bytes):
#   magic CRB1 0x43524231 -- written LAST as the completion flag
#   version -- then group_cnt and the group_size table, then data_len
#   data region -- followed by the CRC16-CCITT checksum (init value 0)
#   and the tail magic 1BRC 0x31425243
SIG_S = 0x43524231
SIG_E = 0x31425243
LOS_TASK_CB_SIZE = 108  # sizeof(LosTaskCB), fallback when group_size[7] is absent
MEM_STATUS_WORDS = 6    # crash-time memory-pool snapshot words


def exc_info_get_phase(phase):
    str = {
        0: "Init",
        1: "Task",
        2: "Irq",
        3: "Exc"
    }
    return str.get(phase, None)


def task_info_get_status(status):
    if status & 0x10 == 0x10:
        return "Running"
    elif status & 0x4 == 0x4:
        return "Ready"
    elif status & 0x20 == 0x20:
        return "Delay"
    elif status & 0x82 == 0x82:
        return "SuspendTime"
    elif status & 0x88 == 0x88:
        return "PendTime"
    elif status & 0x8 == 0x8:
        return "Pend"
    elif status & 0x2 == 0x2:
        return "Suspend"
    elif status & 0x100 == 0x100:
        return "Zombie"
    else:
        return "Invalid"


def crc16_ccitt(data):
    """CRC16-CCITT (x16+x12+x5+1, init 0), bit-identical to the firmware-side CrashinfoCrc16"""
    crc = 0
    for byte in data:
        crc ^= byte << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) if (crc & 0x8000) else (crc << 1)
            crc &= 0xFFFF
    return crc


if __name__ == "__main__":
    with open(bin_path, 'rb') as file:
        data = file.read()
        for byte in data:
            ret.append(f"{byte:02x}")

    with open(txt_path,'w') as file:
        line_index = 0
        for byte in ret:
            file.write(byte)
            line_index += 1
            if line_index >= 16 :
                file.write('\n')
                line_index = 0
            else:
                file.write(' ')

    file = open(bin_path, "rb")
    with open(format_path,'w') as write_file:
        # ---- header: magic / version / group_cnt / group_size[] / data_len ----
        sig_s = struct.unpack('<I', file.read(4))[0]
        # SIG_S: untouched record. 0: the boot-time transfer cleared the flag
        # but the data region survives until the next crash erases the
        # partition - parse it anyway, the CRC check below decides validity.
        # Anything else (0xFFFFFFFF erased / garbage) is rejected here.
        transferred = False
        if sig_s == SIG_S:
            pass
        elif sig_s == 0:
            transferred = True
            print("sig_s cleared: record already transferred, parsing data region anyway")
        else:
            print(f"no valid crash record (sig_s={hex(sig_s)}), partition may be empty or erased")
            sys.exit(1)
        version = struct.unpack('<I', file.read(4))[0]
        write_file.write(f"magic:{hex(sig_s)} version:{version}" + (" (transferred)" if transferred else "") + "\n")
        # Only the v1 (full CB array) and v2 (slim block) layouts are
        # understood; anything else (future or dirty) is rejected instead of
        # being misparsed as one of them.
        if version not in (1, 2):
            print(f"unsupported crash record version: {version}, stop parsing")
            sys.exit(1)

        group_cnt = struct.unpack('<I', file.read(4))[0]
        # The firmware always writes CRASHINFO_GROUP_CNT(10) entries; a torn
        # header can carry anything. The fields below index up to
        # group_size[7], so reject before those indexes exist.
        if group_cnt < 8 or group_cnt > 10:
            print(f"invalid group_cnt: {group_cnt}, record may be torn or dirty")
            sys.exit(1)
        # GROUP SIZE INFO
        group_size = []
        for i in range(group_cnt):
            group_single_size = struct.unpack('<I', file.read(4))[0]
            group_size.append(group_single_size)
        write_file.write('group_cnt:' + str(group_cnt))
        write_file.write(' group_size:' + ' '.join(str(s) for s in group_size) + '\n')

        data_len = struct.unpack('<I', file.read(4))[0]
        write_file.write('data_len:' + str(data_len) + '\n')

        # ---- Integrity check: data-region CRC16 + tail flag ----
        # The data_len word sits in the header (outside the CRC'd region), so
        # validate it and the truncated-read case before unpacking the tail;
        # a record whose CRC does not verify is torn or dirty and parsing
        # stops instead of feeding garbage lengths into struct errors (the
        # C-side parser rejects the same cases).
        if data_len <= 0 or data_len > len(data):
            print(f"invalid data_len: {data_len}, stop parsing (torn record)")
            sys.exit(1)
        data_start = file.tell()
        region = file.read(data_len)
        crc_tail = file.read(6)  # stored crc16 (2B) + tail magic (4B)
        if len(region) != data_len or len(crc_tail) != 6:
            write_file.write(f"data region truncated: want {data_len} bytes, got {len(region)}\n")
            print("truncated data region, stop parsing (torn record)")
            sys.exit(1)
        stored_crc = struct.unpack('<H', crc_tail[:2])[0]
        tail_magic = struct.unpack('<I', crc_tail[2:])[0]
        calc_crc = crc16_ccitt(region)
        if (tail_magic == SIG_E) and (calc_crc == stored_crc):
            write_file.write(f"crc16:0x{stored_crc:04x} verified OK\n")
        else:
            write_file.write(f"crc16 MISMATCH (calc 0x{calc_crc:04x}, stored 0x{stored_crc:04x}, ")
            write_file.write(f"tail {hex(tail_magic)}) - record is torn or dirty\n")
            print("crc16 mismatch, stop parsing (torn or dirty record)")
            sys.exit(1)
        file.seek(data_start)  # back to the data-region start and keep parsing

        # ---- TASK NAME: trust name_len (truncated records with all-zero
        # group_size parse the same way) ----
        task_name_len = struct.unpack('<I', file.read(4))[0]
        write_file.write('task_name:')
        task_name_str = ''
        if 0 < task_name_len < 256:
            name = struct.unpack(f'<{task_name_len}s', file.read(task_name_len))[0]
            task_name_str = name.decode('ascii', errors='replace')
            write_file.write(task_name_str)
        write_file.write('\n')
        file.seek(1, 1)  # skip the trailing '\0'
        # EXC INFO
        write_file.write('==== EXC INFO ====\n')
        exc_info_phase = struct.unpack('<H', file.read(2))[0]
        write_file.write('phase:' + exc_info_get_phase(exc_info_phase) + '\n')
        exc_info_type = struct.unpack('<H', file.read(2))[0]
        write_file.write('type:' + f"{hex(exc_info_type)}" + '\n')
        exc_info_faultAddr = struct.unpack('I', file.read(4))[0]
        write_file.write('faultAddr:' + f"{hex(exc_info_faultAddr)}" + '\n')
        exc_info_thrdPid = struct.unpack('<I', file.read(4)[0:4])[0]
        write_file.write('thrdPid:' + f"{hex(exc_info_thrdPid)}" + '\n')
        exc_info_nestCnt = struct.unpack('<H', file.read(2))[0]
        write_file.write('nestCnt:' + f"{hex(exc_info_nestCnt)}" + '\n')
        exc_info_reserved = struct.unpack('<H', file.read(2))[0]
        write_file.write('reserved:' + f"{hex(exc_info_reserved)}" + '\n')
        exc_info_context = struct.unpack('<I', file.read(4))[0]
        write_file.write('context:' + f"{hex(exc_info_context)}" + '\n')

        # EXC CONTEXT
        write_file.write('==== EXC CONTEXT INFO ====\n')
        exc_context_ccause = struct.unpack('<I', file.read(4))[0]
        write_file.write('ccause:' + f"{hex(exc_context_ccause)}" + '\n')
        exc_context_mcause = struct.unpack('<I', file.read(4))[0]
        write_file.write('mcause:' + f"{hex(exc_context_mcause)}" + '\n')
        exc_context_mtval = struct.unpack('<I', file.read(4))[0]
        write_file.write('mtval:' + f"{hex(exc_context_mtval)}" + '\n')
        exc_context_gp = struct.unpack('<I', file.read(4))[0]
        write_file.write('gp:' + f"{hex(exc_context_gp)}" + '\n')
        # EXC TASK CONTEXT
        exc_task_context_mstatus = struct.unpack('<I', file.read(4))[0]
        exc_task_context_mepc = struct.unpack('<I', file.read(4))[0]
        exc_task_context_tp = struct.unpack('<I', file.read(4))[0]
        exc_task_context_sp = struct.unpack('<I', file.read(4))[0]
        exc_task_context_s11 = struct.unpack('<I', file.read(4))[0]
        exc_task_context_s10 = struct.unpack('<I', file.read(4))[0]
        exc_task_context_s9 = struct.unpack('<I', file.read(4))[0]
        exc_task_context_s8 = struct.unpack('<I', file.read(4))[0]
        exc_task_context_s7 = struct.unpack('<I', file.read(4))[0]
        exc_task_context_s6 = struct.unpack('<I', file.read(4))[0]
        exc_task_context_s5 = struct.unpack('<I', file.read(4))[0]
        exc_task_context_s4 = struct.unpack('<I', file.read(4))[0]
        exc_task_context_s3 = struct.unpack('<I', file.read(4))[0]
        exc_task_context_s2 = struct.unpack('<I', file.read(4))[0]
        exc_task_context_s1 = struct.unpack('<I', file.read(4))[0]
        exc_task_context_s0 = struct.unpack('<I', file.read(4))[0]
        exc_task_context_t6 = struct.unpack('<I', file.read(4))[0]
        exc_task_context_t5 = struct.unpack('<I', file.read(4))[0]
        exc_task_context_t4 = struct.unpack('<I', file.read(4))[0]
        exc_task_context_t3 = struct.unpack('<I', file.read(4))[0]
        exc_task_context_a7 = struct.unpack('<I', file.read(4))[0]
        exc_task_context_a6 = struct.unpack('<I', file.read(4))[0]
        exc_task_context_a5 = struct.unpack('<I', file.read(4))[0]
        exc_task_context_a4 = struct.unpack('<I', file.read(4))[0]
        exc_task_context_a3 = struct.unpack('<I', file.read(4))[0]
        exc_task_context_a2 = struct.unpack('<I', file.read(4))[0]
        exc_task_context_a1 = struct.unpack('<I', file.read(4))[0]
        exc_task_context_a0 = struct.unpack('<I', file.read(4))[0]
        exc_task_context_t2 = struct.unpack('<I', file.read(4))[0]
        exc_task_context_t1 = struct.unpack('<I', file.read(4))[0]
        exc_task_context_t0 = struct.unpack('<I', file.read(4))[0]
        exc_task_context_ra = struct.unpack('<I', file.read(4))[0]
        write_file.write('mstatus:' + f"{hex(exc_task_context_mstatus)}" + '\n')
        write_file.write('mepc:' + f"{hex(exc_task_context_mepc)}" + '\n')
        write_file.write('ra:' + f"{hex(exc_task_context_ra)}" + '\n')
        write_file.write('sp:' + f"{hex(exc_task_context_sp)}" + '\n')
        write_file.write('tp:' + f"{hex(exc_task_context_tp)}" + '\n')
        write_file.write('t0:' + f"{hex(exc_task_context_t0)}" + '\n')
        write_file.write('t1:' + f"{hex(exc_task_context_t1)}" + '\n')
        write_file.write('t2:' + f"{hex(exc_task_context_t2)}" + '\n')
        write_file.write('s0:' + f"{hex(exc_task_context_s0)}" + '\n')
        write_file.write('s1:' + f"{hex(exc_task_context_s1)}" + '\n')
        write_file.write('a0:' + f"{hex(exc_task_context_a0)}" + '\n')
        write_file.write('a1:' + f"{hex(exc_task_context_a1)}" + '\n')
        write_file.write('a2:' + f"{hex(exc_task_context_a2)}" + '\n')
        write_file.write('a3:' + f"{hex(exc_task_context_a3)}" + '\n')
        write_file.write('a4:' + f"{hex(exc_task_context_a4)}" + '\n')
        write_file.write('a5:' + f"{hex(exc_task_context_a5)}" + '\n')
        write_file.write('a6:' + f"{hex(exc_task_context_a6)}" + '\n')
        write_file.write('a7:' + f"{hex(exc_task_context_a7)}" + '\n')
        write_file.write('s2:' + f"{hex(exc_task_context_s2)}" + '\n')
        write_file.write('s3:' + f"{hex(exc_task_context_s3)}" + '\n')
        write_file.write('s4:' + f"{hex(exc_task_context_s4)}" + '\n')
        write_file.write('s5:' + f"{hex(exc_task_context_s5)}" + '\n')
        write_file.write('s6:' + f"{hex(exc_task_context_s6)}" + '\n')
        write_file.write('s7:' + f"{hex(exc_task_context_s7)}" + '\n')
        write_file.write('s8:' + f"{hex(exc_task_context_s8)}" + '\n')
        write_file.write('s9:' + f"{hex(exc_task_context_s9)}" + '\n')
        write_file.write('s10:' + f"{hex(exc_task_context_s10)}" + '\n')
        write_file.write('s11:' + f"{hex(exc_task_context_s11)}" + '\n')
        write_file.write('t3:' + f"{hex(exc_task_context_t3)}" + '\n')
        write_file.write('t4:' + f"{hex(exc_task_context_t4)}" + '\n')
        write_file.write('t5:' + f"{hex(exc_task_context_t5)}" + '\n')
        write_file.write('t6:' + f"{hex(exc_task_context_t6)}" + '\n')

        # BACKTRACE INFO
        write_file.write('==== BACKTRACE INFO ====\n')
        backtrace_count = struct.unpack('<I', file.read(4))[0]
        write_file.write('backtrace count:' + f"{str(backtrace_count)}" + '\n')
        for i in range(backtrace_count):
            backtrace_sp = struct.unpack('<I', file.read(4))[0]
            backtrace_sp_content = struct.unpack('<I', file.read(4))[0]
            write_file.write('sp addr : ' + f"{hex(backtrace_sp)}" + ' , sp content : ' + f"{hex(backtrace_sp_content)}" + '\n')
        # The backtrace area is one fixed STACK_SAVE_SIZE region (v1: 84B,
        # v2: 260B); the count word and count*8 pair bytes are already read,
        # so skip only the remainder. group_size[3] publishes the exact
        # value; a zeroed table (truncated record) falls back to the layout
        # implied by the record version.
        stack_save_size = group_size[3] if group_size[3] > 0 else (260 if version >= 2 else 84)
        move_size = stack_save_size - 4 - backtrace_count * 8
        file.seek(move_size,1)
        task_num = struct.unpack('<I', file.read(4))[0]
        # WATERLINE INFO
        # A normal record stores the water line length in the fourth group
        # size entry; truncated records on the 4KB overflow path carry an
        # all zero group size table and no length on flash, so fall back to
        # the live kernel task slot count of 36 words. On board measurement
        # gave a water line length of 144 bytes, matching what the firmware
        # syserr layer queries via OsTaskWaterLineArrayGet at runtime.
        # The EOF clamp below never reads past the partition end and keeps
        # the per-task table loop safe when it indexes the water line list.
        wl_words = min((group_size[4] // 4) if group_size[4] > 0 else 36, max((len(data) - file.tell()) // 4, 0))
        waterline_group = []
        for i in range(wl_words):
            waterline = struct.unpack('<I', file.read(4))[0]
            waterline_group.append(waterline)
        # TASK INFO
        # The seventh group size entry holds the task control block size;
        # truncated all zero records fall back to the live kernel measured value
        task_info_size = group_size[7] if group_size[7] > 0 else LOS_TASK_CB_SIZE
        task_info_cnt = struct.unpack('<I', file.read(4))[0]
        ## TASK NAME INFO
        task_semId_arr = []
        task_name_arr = []
        for i in range(task_info_cnt):
            task_semId = struct.unpack('<I', file.read(4))[0]
            task_semId_arr.append(task_semId)
            task_name_len = struct.unpack('<I', file.read(4))[0]
            task_name = []
            for i in range(task_name_len):
                char = struct.unpack('<c', file.read(1))[0]
                task_name.append(str(char)[2])
            struct.unpack('<c', file.read(1))[0]
            task_name_arr.append(task_name)

        task_info_addr = file.tell()
        task_info_index = 0
        if version >= 2:
            # v2 dropped the full LosTaskCB array from the record: only the
            # faulting task's CB survives (printed by the slim-block section
            # below), so the per-slot table has nothing to walk. The name
            # list is still complete though, so print it as a name+semid
            # inventory of the tasks that were alive at crash time. No
            # waterline column here: the name list carries no taskId, so
            # per-slot water lines cannot be joined reliably once unused
            # slots shift the two indexes apart.
            if task_name_arr:
                write_file.write('==== ALIVE TASK LIST (v2: name/semid only) ====\n')
                write_file.write('Name              SemID\n')
                write_file.write('----              -----\n')
                for i, name_chars in enumerate(task_name_arr):
                    write_file.write(''.join(name_chars).ljust(18))
                    write_file.write(f"{hex(task_semId_arr[i])}\n")
            task_num = 0
        else:
            write_file.write('==== TASK INFO ====\n')
            write_file.write('Name              TaskEntryAddr       TID    Priority   Status       StackSize    ')
            write_file.write('WaterLine      StackPoint   TopOfStack   SemID        EventMask\n')
            write_file.write('----              -------------       ---    --------   ------       ---------    ')
            write_file.write('---------      ----------   ----------   -----        ---------\n')
            # Dirty-data clamp: an oversized task_num makes seek/read run past the
            # file end and break parsing; cap it by the number of entries the
            # remaining file space can hold
            max_tasks = max((len(data) - task_info_addr) // max(task_info_size, 1), 0)
            task_num = min(task_num, max_tasks)
        for i in range(task_num):
            if task_info_index >= len(task_name_arr):
                break
            file.seek(task_info_addr + i * task_info_size, 0)
            task_info_stackPointer = struct.unpack('<I', file.read(4))[0]
            task_info_taskStatus = struct.unpack('<H', file.read(2))[0]
            if task_info_get_status(task_info_taskStatus) == "Invalid" :
                continue
            task_info_priority = struct.unpack('<H', file.read(2))[0]
            task_info_flag = struct.unpack('<I', file.read(4))[0]
            task_info_stackSize = struct.unpack('<I', file.read(4))[0]
            task_info_topOfStack = struct.unpack('<I', file.read(4))[0]
            task_info_taskId = struct.unpack('<I', file.read(4))[0]
            task_info_taskEntry = struct.unpack('<I', file.read(4))[0]
            task_info_taskSemCb = struct.unpack('<I', file.read(4))[0]
            task_info_param1 = struct.unpack('<I', file.read(4))[0]
            task_info_param2 = struct.unpack('<I', file.read(4))[0]
            task_info_param3 = struct.unpack('<I', file.read(4))[0]
            task_info_param4 = struct.unpack('<I', file.read(4))[0]
            task_info_param5 = struct.unpack('<I', file.read(4))[0]
            task_info_param6 = struct.unpack('<I', file.read(4))[0]
            task_info_param7 = struct.unpack('<I', file.read(4))[0]
            task_info_param8 = struct.unpack('<I', file.read(4))[0]
            task_info_param9 = struct.unpack('<I', file.read(4))[0]
            task_info_param10 = struct.unpack('<I', file.read(4))[0]
            task_info_param11 = struct.unpack('<I', file.read(4))[0]
            task_info_eventmask = struct.unpack('<I', file.read(4))[0]

            write_file.write(''.join(task_name_arr[task_info_index]).ljust(18))
            write_file.write(f"{hex(task_info_taskEntry)}".ljust(20))
            write_file.write(f"{hex(task_info_taskId)}".ljust(7))
            write_file.write(f"{str(task_info_priority)}".ljust(11))
            write_file.write(task_info_get_status(task_info_taskStatus).ljust(13))
            write_file.write(f"{hex(task_info_stackSize)}".ljust(13))
            write_file.write(f"{hex(waterline_group[i] if i < len(waterline_group) else 0)}".ljust(15))
            write_file.write(f"{hex(task_info_stackPointer)}".ljust(13))
            write_file.write(f"{hex(task_info_topOfStack)}".ljust(13))

            write_file.write(f"{hex(task_semId_arr[task_info_index])}".ljust(13))
            write_file.write(f'{hex(task_info_eventmask)}' + '\n')
            task_info_index += 1
            line_index = 0

        # ---- v2 slim task block + MEM SNAPSHOT ----
        # v2 (version >= 2) replaced the full CB array with a slim block
        # |4B taskId|108B faulting-task CB| right after the task list; the
        # mem snapshot follows it (112B past the task list when the CB is
        # present, 4B for the 0xFFFFFFFF interrupt-phase placeholder that
        # carries no CB). v1 records keep the full array and the mem
        # snapshot follows the array.
        if version >= 2:
            file.seek(task_info_addr, 0)
            slim_id, = struct.unpack('<I', file.read(4))
            if slim_id != 0xFFFFFFFF:
                slim = file.read(LOS_TASK_CB_SIZE)
                # only the first 84B carry interpreted fields (stackPointer/
                # status/priority/flags/stackSize/topOfStack/taskId/taskEntry);
                # the remaining words are unpacked as opaque padding
                (sp, status, prio, _flag, stack_size, top, tid, entry, _semcb,
                 _p1, _p2, _p3, _p4, _p5, _p6, _p7, _p8, _p9, _p10, _p11, _p12,
                 eventmask) = struct.unpack('<IHH' + 'I' * 19, slim[:84])
                write_file.write('==== FAULTING TASK (v2 slim) ====\n')
                write_file.write(task_name_str.ljust(18))
                write_file.write(f"{hex(entry)}".ljust(20))
                write_file.write(f"{hex(tid)}".ljust(7))
                write_file.write(f"{str(prio)}".ljust(11))
                write_file.write(task_info_get_status(status).ljust(13))
                write_file.write(f"{hex(stack_size)}".ljust(13))
                wl = waterline_group[tid] if tid < len(waterline_group) else 0
                write_file.write(f"{hex(wl)}".ljust(15) + '\n')
                mem_offset = task_info_addr + 4 + LOS_TASK_CB_SIZE
            else:
                mem_offset = task_info_addr + 4
        elif task_num > 0:
            mem_offset = task_info_addr + task_num * task_info_size
        else:
            mem_offset = 0
        # ---- MEM SNAPSHOT (crash time): follows the task block in every layout ----
        if mem_offset > 0 and mem_offset + MEM_STATUS_WORDS * 4 <= len(data):
            file.seek(mem_offset, 0)
            mem_words = struct.unpack(f'<{MEM_STATUS_WORDS}I', file.read(MEM_STATUS_WORDS * 4))
            if mem_words[0] != 0xFFFFFFFF and mem_words[1] != 0xFFFFFFFF:
                write_file.write('==== MEM SNAPSHOT (crash time) ====\n')
                write_file.write('totalUsed:' + str(mem_words[0]) + '\n')
                write_file.write('totalFree:' + str(mem_words[1]) + '\n')
                write_file.write('maxFreeNode:' + str(mem_words[2]) + '\n')
                write_file.write('usedNodeNum:' + str(mem_words[3]) + '\n')
                write_file.write('freeNodeNum:' + str(mem_words[4]) + '\n')
                write_file.write('usageWaterLine:' + str(mem_words[5]) + '\n')
    print('crash info resolve done')
