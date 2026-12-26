#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compare the Windows normal-call frames with the stock ARM64 serializers.

An offline check of one pinned build with modeled route/controller inputs.
Read the library directly into memory. No vendor file is extracted to disk.
No device, real speech, shared calibration, real HAL, or live OS is involved.
"""
import hashlib
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM, UC_HOOK_CODE
from unicorn.arm64_const import (UC_ARM64_REG_PC, UC_ARM64_REG_SP, UC_ARM64_REG_X0,
                                 UC_ARM64_REG_X1, UC_ARM64_REG_X2, UC_ARM64_REG_X30)

ROOT = Path(__file__).resolve().parents[2]
DIGEST = "2e8db767ba4f36d86729ce909e859cb6ea1209ea2bc7fe6c6296718a1387b190"
DRIVER, VTABLE, INFO, MSG, FRAME = 0x500000, 0x501000, 0x502000, 0x503000, 0x504000
VECTOR, PA, ENHANCER, STUB, END = 0x505000, 0x506000, 0x507000, 0x508000, 0x509000
REGIONS = ((0x1b9260, 0x1b9ad4), (0x1b9ae0, 0x1b9b44), (0x1c7180, 0x1c71a8),
           (0x1cff30, 0x1d00b0), (0x2cbf40, 0x2cc000), (0x2ccb80, 0x2ccbc0))


def serialize(hal, output):
    u = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    u.mem_map(0, 0x600000)
    for lo, hi in REGIONS:
        u.mem_write(lo, hal[lo:hi])
    u.reg_write(UC_ARM64_REG_SP, 0x5ff000)
    heap = 0x510000
    # No BT, no AP DSP, no AP speech tuning table, no SmartPA echo stream.
    # Two amplifiers. Leave optional enhancement bits and mute clear.
    calls = {0x43b6a0: 0, 0x43b6e0: 0, 0x43d6b0: PA, 0x43b840: 0, 0x43d6c0: 0,
             0x43ca20: PA, 0x43d6f0: 1, 0x43d700: 0, 0x43d710: 0, 0x43d5b0: ENHANCER,
             STUB: 0, STUB + 4: 1, STUB + 8: 0}
    for at in [*calls, 0x43b670, 0x43b7c0]:
        u.mem_write(at, struct.pack("<I", 0xd65f03c0))

    def local_call(cpu, pc, size, _):
        nonlocal heap
        if any(a <= pc < b for a, b in REGIONS):
            return
        x0 = cpu.reg_read(UC_ARM64_REG_X0)
        if pc == 0x43b670:  # operator new for short device vectors
            assert 0 < x0 <= 128 and heap < 0x520000
            cpu.reg_write(UC_ARM64_REG_X0, heap)
            heap += 128
        elif pc == 0x43b7c0:
            src = cpu.reg_read(UC_ARM64_REG_X1)
            n = cpu.reg_read(UC_ARM64_REG_X2)
            assert 0 < n <= 128
            cpu.mem_write(x0, bytes(cpu.mem_read(src, n)))
        elif pc in calls:
            cpu.reg_write(UC_ARM64_REG_X0, calls[pc])
        else:
            raise AssertionError(f"unmodeled HAL call at {pc:#x}")

    u.hook_add(UC_HOOK_CODE, local_call)

    def invoke(pc, *args):
        for i, arg in enumerate(args):
            u.reg_write(UC_ARM64_REG_X0 + i, arg)
        u.reg_write(UC_ARM64_REG_X30, END)
        u.emu_start(pc, END, timeout=1000000, count=4000)
        assert u.reg_read(UC_ARM64_REG_PC) == END
        return u.reg_read(UC_ARM64_REG_X0)

    for command in (0x2f20, 0x2f21):
        for answer in (0xaf20, 0xaf21, 0xaf2b, command):
            assert invoke(0x2ccb80, command, answer) == int((command | 0x8000) == answer)

    u.mem_write(DRIVER, struct.pack("<Q", VTABLE))
    for slot, fn in [(0x300, STUB), (0x310, 0x1c7180), (0x350, STUB + 8), (0x418, STUB + 4)]:
        u.mem_write(VTABLE + slot, struct.pack("<Q", fn))
    for addr, offset, device in [(VECTOR, 0x268, 0x80000004), (VECTOR + 16, 0x280, output)]:
        u.mem_write(addr, struct.pack("<I", device))
        u.mem_write(DRIVER + offset, struct.pack("<QQQ", addr, addr + 4, addr + 4))
    u.mem_write(DRIVER + 0x1d0, bytes([invoke(0x2cbf40, 48000)]))
    u.mem_write(DRIVER + 0x2e8, bytes([12]))
    assert invoke(0x1b9260, DRIVER, INFO) == 0
    result = bytearray()
    for start in (True, False):
        if start:
            assert invoke(0x1b9b10, DRIVER, MSG, 0x2f20, 0x19, INFO, 128) == 0
        else:
            assert invoke(0x1b9ae0, DRIVER, MSG, 0x2f21, 0, 0) == 0
        u.mem_write(FRAME, bytes(0x1000))
        assert invoke(0x1cff30, DRIVER, MSG, FRAME) == 0
        n, = struct.unpack("<H", u.mem_read(FRAME + 0xd82, 2))
        assert n == (150 if start else 16)
        frame = u.mem_read(FRAME, n)
        if start:
            # The Linux char port replaces the data size with the write size.
            struct.pack_into("<I", frame, 4, n)
        result.extend(frame)
    return bytes(result)


def main():
    if len(sys.argv) != 2:
        raise SystemExit("pass the existing read-only stock vendor.img path")
    hal = subprocess.check_output(["dump.erofs", "--cat", "--path=/lib64/hw/audio.primary.mediatek.so",
                                   sys.argv[1]])
    if hashlib.sha256(hal).hexdigest() != DIGEST:
        raise SystemExit("unsupported HAL revision")
    expected = serialize(hal, 4) + serialize(hal, 2)
    with tempfile.TemporaryDirectory(dir=Path.home() / "out", prefix="voice-check-") as tmp:
        binary = Path(tmp) / "voice"
        subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1",
                        ROOT / "MtkWwan/MdmVoice.c", ROOT / "PhoneApp/SpeechClient.c",
                        ROOT / "PhoneApp/Tests/VoiceTest.c", "-o", binary],
                       env=dict(os.environ, TMPDIR=tmp), check=True)
        actual = subprocess.check_output([binary, "--frames"])
    if actual != expected:
        diff = [(i, a, b) for i, (a, b) in enumerate(zip(actual, expected)) if a != b]
        raise AssertionError((len(actual), len(expected), diff[:12]))
    print("Stock ARM64 HAL vs modem driver: ON/OFF frames and ACK pairs match (modeled routes)")


if __name__ == "__main__":
    main()
