#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline G3D1 V1.08 sensor transport and optical catalog checks.

The two RV32 sequences run up to the vendor branch instructions. Only
their standard instruction prefixes execute. The conditional targets,
LIST reply and optical descriptor tables are checked statically. No
peripheral, live sensor, RTOS or optical chip response is simulated.
"""
import argparse
import hashlib
from pathlib import Path
import re
import struct
import subprocess
import sys

from unicorn import Uc, UC_ARCH_RISCV, UC_MODE_RISCV32
from unicorn.riscv_const import UC_RISCV_REG_A0, UC_RISCV_REG_A1, UC_RISCV_REG_PC

SCP = "2b8987e9a523494e9705fd899e4f99e3b25416657aa070367df5ae62b4534058"
MODULE = "5bb8c309d0de02750f3d7fa32330a3f2e00dc2f22173bad5eafcc44546a6cf28"


def check_ap(module):
    if hashlib.sha256(module.read_bytes()).hexdigest() != MODULE:
        raise ValueError("Need the stock G3D1 sensorhub.ko")
    text = subprocess.check_output(["llvm-objdump", "-t", "-dr", "--no-show-raw-insn", module], text=True)
    symbol = re.search(r"^([0-9a-f]+)\s+l\s+O\s+\.bss\s+0*1 sensor_comm_sequence$", text, re.M)
    assert symbol
    target = ".bss+0x%x" % int(symbol[1], 16)
    for name in ("sensor_comm_ctrl_send", "sensor_comm_notify", "sensor_comm_notify_bypass"):
        body = text.split("<" + name + ">:\n", 1)[1].split("\n\n", 1)[0]
        assert body.count(target) >= 3, name
    print("Android control, notify and bypass share", target)


def check_link(tcm):
    cpu = Uc(UC_ARCH_RISCV, UC_MODE_RISCV32)
    cpu.mem_map(0, 0xc0000)
    cpu.mem_write(0, tcm)
    last = 0xa79dc
    incoming = 0xbd000
    cpu.mem_write(last, bytes(4))

    def receive(seq, notify):
        start, end = (0x1d506, 0x1d524) if notify else (0x1d328, 0x1d346)
        cpu.mem_write(incoming, bytes([seq]))
        cpu.reg_write(UC_RISCV_REG_A1, incoming)
        cpu.emu_start(start, end, count=16)
        assert cpu.reg_read(UC_RISCV_REG_PC) == end
        assert struct.unpack("<I", cpu.mem_read(last, 4))[0] == seq
        return cpu.reg_read(UC_RISCV_REG_A0)

    assert [receive(i, False) for i in (1, 2, 3)] == [1, 1, 1]
    assert receive(1, True) == 254  # old split counter
    cpu.mem_write(last, struct.pack("<I", 3))
    assert receive(4, True) == receive(5, False) == 1
    cpu.mem_write(last, struct.pack("<I", 254))
    assert receive(255, True) == receive(0, False) == 1
    # Delta checks and the READY exception. Control failure reaches the
    # error path at 1d388. Notify delta 1 goes to 1d530, the other path
    # checks command 4 and branches to 1d58e for the error.
    for offset, encoding in ((0x1d346, 0x04152167), (0x1d524, 0x00151667), (0x1d52c, 0x06452167)):
        assert struct.unpack_from("<I", tcm, offset)[0] == encoding
    # LIST forwards byte zero into the worker and copies it to the reply.
    for offset, encoding in ((0x1d6a6, 0x00054583), (0x1d77e, 0x01210023),
                             (0x1e266, 0x0005c503), (0x1e272, 0x00a10423)):
        assert struct.unpack_from("<I", tcm, offset)[0] == encoding
    print("RV55_A shared counter and wrap passed. LIST delta after three controls: 254 -> 1")


def check_optical(tcm, dram):
    def name(p):
        region, pos = (dram, p - 0x200000) if p >= 0x200000 else (tcm, p)
        return region[pos:pos + 48].split(b"\0", 1)[0].decode("ascii")

    # The stock configuration reader at 2001be selects 21 rows of 16 bytes.
    devices = {}
    for i in range(21):
        key, _, value, _ = struct.unpack_from("<4I", dram, 0xf4f8 + 16 * i)
        if name(key) == "name":
            props = devices.setdefault(name(value), {})
        else:
            props[name(key)] = value
    optic = devices["stk3x1x"]
    assert optic["bus_id"] == devices["qmc6308"]["bus_id"] == 2
    assert (optic["slave_addr"], devices["qmc6308"]["slave_addr"]) == (0x48, 0x2c)
    assert (optic["eint_num"], optic["polling_mode_als"], optic["polling_mode_ps"]) == (11, 1, 0)
    assert struct.unpack_from("<I", tcm, 0x7bcec)[0] == 0x2019ac
    # The probe reads one byte from 0x3e before the two-row registration.
    assert struct.unpack_from("<I", dram, 0x1c04)[0] == 0x03e00593
    for i, (model, wire) in enumerate((("stk3x1x_als", 5), ("stk3x1x_ps", 8))):
        kind, modelp, vendorp = struct.unpack_from("<B7xII", tcm, 0x5d9b4 + 16 * i)
        assert name(modelp) == model and name(vendorp) == "sensortek"
        assert tcm[0x7a994 + 2 * kind:0x7a996 + 2 * kind] == bytes((kind, wire))
        assert struct.unpack_from("<II", tcm, 0x7aa6c + 8 * kind) == (kind, 1)
    print("Stock STK3x1x pair uses SCP bus 2, address 0x48, types 5 and 8, gain 1")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("scp", help="stock scp.img path, or - for stdin")
    parser.add_argument("module", type=Path, help="stock sensorhub.ko")
    args = parser.parse_args()
    if not __debug__:
        parser.error("Run with assertions enabled")
    data = sys.stdin.buffer.read() if args.scp == "-" else Path(args.scp).read_bytes()
    if hashlib.sha256(data).hexdigest() != SCP:
        raise ValueError("Need the stock G3D1 V1.08 scp.img")
    tcm = data[0x200:0xbf800]
    check_ap(args.module)
    check_link(tcm)
    check_optical(tcm, data[0xc08c0:0x106600])


if __name__ == "__main__":
    main()
