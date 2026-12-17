#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Execute the linked Windows ARM64 ROM I/O leaves; the EMI is synthetic RAM."""
import argparse
import hashlib
import re
import struct
from pathlib import Path
from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM, UC_HOOK_CODE, UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE, UC_MEM_WRITE
from unicorn.arm64_const import UC_ARM64_REG_PC, UC_ARM64_REG_SP, UC_ARM64_REG_X0, UC_ARM64_REG_X1, UC_ARM64_REG_X2, UC_ARM64_REG_X3, UC_ARM64_REG_X30

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("link_map", type=Path)
    args = parser.parse_args()
    data = args.image.read_bytes()
    pe, = struct.unpack_from("<I", data, 0x3c)
    assert data[:2] == b"MZ" and data[pe:pe+6] == b"PE\0\0\x64\xaa"
    count, = struct.unpack_from("<H", data, pe+6)
    opt_size, = struct.unpack_from("<H", data, pe+20)
    opt = pe+24
    base, = struct.unpack_from("<Q", data, opt+24)
    image_size, headers = struct.unpack_from("<II", data, opt+56)
    imports_rva, = struct.unpack_from("<I", data, opt+120)
    symbols = dict(re.findall(r"(?m)^\s*[0-9a-fA-F]{4}:[0-9a-fA-F]{8}\s+(\S+)\s+([0-9a-fA-F]{16})\s+",
                              args.link_map.read_text()))
    functions = {name: int(symbols[name], 16) for name in ("WriteEmi", "ReadEmi", "ResetCoredumpEmi")}
    uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    uc.mem_map(base, (image_size+4095)&~4095)
    uc.mem_write(base, data[:headers])
    for n in range(count):
        section = opt+opt_size+40*n
        _, rva, size, raw = struct.unpack_from("<IIII", data, section+8)
        if size:
            uc.mem_write(base+rva, data[raw:raw+size])
    end, trap, stack = 0x10000000, 0x11000000, 0x12000000
    owner, source, dest, emi = 0x13000000, 0x14000000, 0x14100000, 0x20000000
    phys, span = 0x59000000, 0x500000
    for address, size in ((end, 4096), (trap, 65536), (stack, 0x10000), (owner, 0x1000),
                          (source, 0x100000), (dest, 0x1000), (emi, span)):
        uc.mem_map(address, size)
    # ARM64 MTK_CONN_BOOTSTRAP prefix: Window, Reset, Emi, EmiBase.
    uc.mem_write(owner, struct.pack("<QQQQ", 0, 0, emi, phys))
    read32 = lambda a: struct.unpack("<I", uc.mem_read(a, 4))[0]
    read64 = lambda a: struct.unpack("<Q", uc.mem_read(a, 8))[0]
    def cstr(address):
        out = bytearray()
        while (value := uc.mem_read(address+len(out), 1)[0]):
            out.append(value)
        return out.decode()
    imported = {}
    desc = base+imports_rva
    while read32(desc+12):
        lookup = base+read32(desc)
        iat = base+read32(desc+16)
        index = 0
        while (name_rva := read64(lookup+8*index)):
            assert name_rva < image_size
            address = trap+len(imported)*4
            imported[address] = cstr(base+name_rva+2)
            uc.mem_write(address, b"\xc0\x03\x5f\xd6")  # ret
            uc.mem_write(iat+8*index, struct.pack("<Q", address))
            index += 1
        desc += 20
    def mock_import(machine, address, size, _):
        name = imported[address]
        assert name in ("memcpy", "memmove", "memset"), ("unexpected kernel import", name)
        to, src, length = [machine.reg_read(reg) for reg in (UC_ARM64_REG_X0, UC_ARM64_REG_X1, UC_ARM64_REG_X2)]
        assert not (emi <= to < emi+span or emi <= src < emi+span), "generic memory operation touched EMI"
        payload = bytes([src & 0xff])*length if name == "memset" else bytes(machine.mem_read(src, length))
        machine.mem_write(to, payload)
    uc.hook_add(UC_HOOK_CODE, mock_import, begin=trap, end=trap+65535)
    access_state = [0, 0, None, 0]
    def emi_access(machine, access, address, width, value, _):
        low, high, expect_write, _ = access_state
        assert width == 4 and low <= address and address+width <= high and address % 4 == 0
        assert (access == UC_MEM_WRITE) == expect_write
        access_state[3] += 1
    uc.hook_add(UC_HOOK_MEM_READ | UC_HOOK_MEM_WRITE, emi_access, begin=emi, end=emi+span-1)
    def execute(name, address, buffer, length, ok, writing):
        access_state[:] = [emi+address-phys, emi+address-phys+length, writing, 0]
        for reg, value in ((UC_ARM64_REG_X0, owner), (UC_ARM64_REG_X1, address), (UC_ARM64_REG_X2, buffer),
                           (UC_ARM64_REG_X3, length), (UC_ARM64_REG_SP, stack+0x10000-16), (UC_ARM64_REG_X30, end)):
            uc.reg_write(reg, value)
        uc.emu_start(functions[name], end, count=5_000_000)
        assert uc.reg_read(UC_ARM64_REG_PC) == end, "instruction limit"
        result = uc.reg_read(UC_ARM64_REG_X0)&0xffffffff
        assert result == (0 if ok else 0xc000000d), (name, hex(result))
        assert access_state[3] == (length//4 if ok else 0)
    # Test the actual production reset routine against a fully guarded 5 MiB.
    # Isolate this from the next ROM transfer assertions.
    marker = b"\xa7"*span
    uc.mem_write(emi, marker)
    lo, hi = 0x88000, 0x150000
    access_state[:] = [emi+lo, emi+hi, True, 0]
    uc.reg_write(UC_ARM64_REG_X0, owner)
    uc.reg_write(UC_ARM64_REG_SP, stack+0x10000-16)
    uc.reg_write(UC_ARM64_REG_X30, end)
    uc.emu_start(functions["ResetCoredumpEmi"], end, count=5_000_000)
    assert uc.reg_read(UC_ARM64_REG_PC) == end and access_state[3] == (hi-lo)//4
    assert bytes(uc.mem_read(emi, span)) == marker[:lo]+bytes(hi-lo)+marker[hi:]
    print(f"PASS: exact coredump clear [0x{lo:X}, 0x{hi:X}); all other EMI preserved")

    count_write = count_read = 0
    for variant in ("1d", "1e"):
        for part, offset in (("bt", 0x170000), ("wifi", 0x2a0000), ("mcu", 0)):
            raw = (args.image.parent/f"soc2_2_ram_{part}_{variant}_1_hdr.bin").read_bytes()[48:]
            guard = b"\xa7"*4
            if offset:
                uc.mem_write(emi+offset-4, guard)
            uc.mem_write(emi+offset+len(raw), guard)
            uc.mem_write(source, raw)
            execute("WriteEmi", phys+offset, source, len(raw), True, True)
            assert bytes(uc.mem_read(emi+offset, len(raw))) == raw
            assert bytes(uc.mem_read(emi+offset+len(raw), 4)) == guard
            if offset:
                assert bytes(uc.mem_read(emi+offset-4, 4)) == guard
            count_write += len(raw)//4
            for n in (0, len(raw)-256):
                execute("ReadEmi", phys+offset+n, dest+1, 256, True, False)
                assert bytes(uc.mem_read(dest+1, 256)) == raw[n:n+256]
                count_read += 64
    for name, writing in (("WriteEmi", True), ("ReadEmi", False)):
        for address, size in ((phys-4, 4), (phys+1, 4), (phys+span-4, 8), (phys, 3), (phys, 0)):
            execute(name, address, source, size, False, writing)
    execute("WriteEmi", phys, source+1, 4, False, True)
    execute("ReadEmi", phys, dest, 260, False, False)
    print(f"Released PE ARM64 sha256={hashlib.sha256(data).hexdigest()}")
    print(f"PASS: six stock ROM writes ({count_write} aligned dwords), 12 first/last chunk readbacks "
          f"({count_read} aligned dwords), 12 rejected ranges/layouts with zero EMI accesses")

if __name__ == "__main__":
    main()
