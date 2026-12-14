#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run MnlPortableTest.exe (arm64-pc-windows-msvc, no imports) under Unicorn.

Usage: unicorn_run.py MnlPortableTest.exe LIBMNL

The test executable runs the formatter, scanner and AAPCS64 thunk tables
and loads LIBMNL with MnlElfLoad into an arena this script maps. The mapped
image is then compared with the file by check_relocations.py, and the page
protections the loader requested are checked. No Windows OS is involved:
this proves the Windows-compiled code paths, not the Windows memory API.
"""
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM, UC_HOOK_MEM_INVALID
from unicorn.arm64_const import UC_ARM64_REG_PC, UC_ARM64_REG_SP, UC_ARM64_REG_X0, UC_ARM64_REG_X30, \
    UC_ARM64_REG_TPIDR_EL0

STACK, STACK_SIZE = 0x400000000, 0x200000
ARENA, ARENA_SIZE = 0x200000000, 0x2000000
FILE = 0x300000000
SENTINEL = 0x500000000
PROT_READ, PROT_WRITE, PROT_EXEC = 1, 2, 4


def fail(message):
    print('FAIL', message)
    sys.exit(1)


def load_pe(uc, data):
    pe = struct.unpack_from('<I', data, 0x3c)[0]
    if data[:2] != b'MZ' or data[pe:pe + 4] != b'PE\0\0':
        fail('not a PE image')
    machine, sections = struct.unpack_from('<HH', data, pe + 4)
    optional = pe + 24
    optional_size = struct.unpack_from('<H', data, pe + 20)[0]
    if machine != 0xaa64 or struct.unpack_from('<H', data, optional)[0] != 0x20b:
        fail('not an ARM64 PE32+ image')
    entry = struct.unpack_from('<I', data, optional + 16)[0]
    base = struct.unpack_from('<Q', data, optional + 24)[0]
    size, headers = struct.unpack_from('<II', data, optional + 56)
    directories = optional + 112
    export_rva, _ = struct.unpack_from('<II', data, directories)
    import_rva, import_size = struct.unpack_from('<II', data, directories + 8)
    if import_size:
        fail('the test executable must not import anything')
    uc.mem_map(base, (size + 0xfff) & ~0xfff)
    uc.mem_write(base, data[:headers])
    for i in range(sections):
        off = optional + optional_size + 40 * i
        virtual_size, rva, raw_size, raw = struct.unpack_from('<IIII', data, off + 8)
        if raw_size:
            uc.mem_write(base + rva, data[raw:raw + min(raw_size, max(virtual_size, raw_size))])
    exports = {}
    if export_rva:
        d = bytes(uc.mem_read(base + export_rva, 40))
        count, names = struct.unpack_from('<II', d, 20)
        functions, name_table, ordinals = struct.unpack_from('<III', d, 28)
        for i in range(names):
            name_rva = struct.unpack('<I', uc.mem_read(base + name_table + 4 * i, 4))[0]
            ordinal = struct.unpack('<H', uc.mem_read(base + ordinals + 2 * i, 2))[0]
            rva = struct.unpack('<I', uc.mem_read(base + functions + 4 * ordinal, 4))[0]
            name = bytes(uc.mem_read(base + name_rva, 64)).split(b'\0')[0].decode()
            exports[name] = base + rva
    return base + entry, exports


def main():
    exe, lib = Path(sys.argv[1]), Path(sys.argv[2])
    library = lib.read_bytes()
    uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM)

    def invalid(uc_, access, address, size, value, _):
        print('invalid memory access kind %d at %#x size %d pc %#x' %
              (access, address, size, uc_.reg_read(UC_ARM64_REG_PC)), file=sys.stderr)
        return False

    uc.hook_add(UC_HOOK_MEM_INVALID, invalid)
    entry, exports = load_pe(uc, exe.read_bytes())
    state = exports.get('MnlTestState')
    if not state:
        fail('MnlTestState is not exported')
    uc.mem_map(STACK, STACK_SIZE)
    uc.mem_map(ARENA, ARENA_SIZE)
    uc.mem_map(FILE, (len(library) + 0xfff) & ~0xfff)
    uc.mem_write(FILE, library)
    uc.mem_map(SENTINEL, 0x1000)
    uc.mem_write(state, struct.pack('<QQQQQ', 0x315453454c4e4d, ARENA, ARENA_SIZE, FILE, len(library)))
    uc.reg_write(UC_ARM64_REG_SP, STACK + STACK_SIZE - 64)
    uc.reg_write(UC_ARM64_REG_X30, SENTINEL)
    uc.reg_write(UC_ARM64_REG_TPIDR_EL0, 0)
    started = time.monotonic()
    uc.emu_start(entry, SENTINEL, timeout=900 * 1000 * 1000)
    if uc.reg_read(UC_ARM64_REG_PC) != SENTINEL:
        fail('TestMain did not return (pc %#x)' % uc.reg_read(UC_ARM64_REG_PC))
    result = uc.reg_read(UC_ARM64_REG_X0) & 0xffffffff

    # MNL_TEST_STATE layout (MnlPortableTest.c)
    raw = bytes(uc.mem_read(state, 0x2000))
    checks, failures, load_status, imports = struct.unpack_from('<iiiI', raw, 40)
    image_base, image_span, min_vaddr = struct.unpack_from('<QQQ', raw, 56)
    counts = struct.unpack_from('<6I', raw, 80)
    protects, flushes = struct.unpack_from('<II', raw, 104)
    protect = [struct.unpack_from('<QQI', raw, 112 + 24 * i) for i in range(min(protects, 64))]
    import_base = 112 + 24 * 64
    bindings = [struct.unpack_from('<QQ', raw, import_base + 16 * i) for i in range(imports)]
    report_offset = import_base + 16 * 256 + 32
    report_length = struct.unpack_from('<I', raw, report_offset)[0]
    report = bytes(uc.mem_read(state + report_offset + 8, report_length)).decode(errors='replace')
    print(report, end='')
    print('Windows-compiled tests: %d checks, %d failures, TestMain returned %d in %.1f s' %
          (checks, failures, result, time.monotonic() - started))
    if failures or result or load_status:
        fail('portable tests failed (load status %d)' % load_status)

    # protections: no page both writable and executable, and all three kinds
    final = {}
    for address, size, prot in protect:
        for page in range(address, address + size, 0x1000):
            final[page] = prot
    if any(p & PROT_WRITE and p & PROT_EXEC for p in final.values()):
        fail('a page was made writable and executable')
    kinds = {p for p in final.values()}
    if not {PROT_READ | PROT_EXEC, PROT_READ, PROT_READ | PROT_WRITE} <= kinds or not flushes:
        fail('expected r-x, r-- and rw- pages and an instruction cache flush, got %s' % sorted(kinds))

    with tempfile.TemporaryDirectory() as folder:
        folder = Path(folder)
        (folder / 'image.bin').write_bytes(bytes(uc.mem_read(image_base, image_span)))
        lines = ['base %x' % image_base, 'min_vaddr %x' % min_vaddr, 'span %x' % image_span,
                 'counts relr %d rela %d packed %d jump_slot %d abs64 %d imports %d' % counts]
        for page in range(image_base, image_base + image_span, 0x1000):
            if final.get(page, 0) == 0:
                lines.append('gap %x' % (page - image_base))
        for name, target in bindings:
            text = bytes(uc.mem_read(name, 128)).split(b'\0')[0].decode()
            lines.append('import %s %x' % (text, target))
        (folder / 'image.txt').write_text('\n'.join(lines) + '\n')
        check = subprocess.run([sys.executable, '-I', str(Path(__file__).with_name('check_relocations.py')),
                                str(lib), str(folder)], text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        print('Windows-compiled loader:', check.stdout.strip())
        if check.returncode:
            sys.exit(1)


if __name__ == '__main__':
    main()
