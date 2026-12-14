#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compare an image mapped by the MNL host loader with the ELF file.

Usage: check_relocations.py LIBMNL IMAGE_DIR

IMAGE_DIR holds image.bin and image.txt written by MnlHostTest right after
MnlHostCreate. This script rebuilds the expected image from the file on its
own (segments, BSS, RELR, Android APS2 packed RELA, DT_RELA, DT_JMPREL) and
requires every byte to match, every import to be bound to the address the
shim table reports, and the counts the loader reported to agree.
"""
import struct
import sys
from pathlib import Path

PT_LOAD, PT_DYNAMIC = 1, 2
DT_NULL, DT_STRTAB, DT_SYMTAB, DT_RELA, DT_RELASZ, DT_JMPREL, DT_PLTRELSZ = 0, 5, 6, 7, 8, 23, 2
DT_RELR, DT_RELRSZ, DT_GNU_HASH = 36, 35, 0x6ffffef5
DT_ANDROID_RELA, DT_ANDROID_RELASZ = 0x60000011, 0x60000012
DT_ANDROID_RELR, DT_ANDROID_RELRSZ = 0x6fffe000, 0x6fffe001
R_ABS64, R_GLOB_DAT, R_JUMP_SLOT, R_RELATIVE = 257, 1025, 1026, 1027


def fail(message):
    print('FAIL', message)
    sys.exit(1)


class Elf:
    def __init__(self, data):
        self.d = data
        if data[:4] != b'\x7fELF' or data[4] != 2 or data[5] != 1:
            fail('not ELF64 little endian')
        e_type, e_machine = struct.unpack_from('<HH', data, 16)
        if e_type != 3 or e_machine != 183:
            fail('not an AArch64 shared object')
        phoff = struct.unpack_from('<Q', data, 32)[0]
        phentsize, phnum = struct.unpack_from('<HH', data, 54)
        self.loads, self.dynamic = [], None
        for i in range(phnum):
            p_type, _flags, off, vaddr, _paddr, filesz, memsz, _align = struct.unpack_from(
                '<IIQQQQQQ', data, phoff + i * phentsize)
            if p_type == PT_LOAD:
                self.loads.append((vaddr, off, filesz, memsz))
            elif p_type == PT_DYNAMIC:
                self.dynamic = (vaddr, off, filesz)
        self.min_vaddr = min(v for v, _, _, _ in self.loads) & ~0xfff

    def read(self, vaddr, size):
        for v, off, filesz, _ in self.loads:
            if v <= vaddr and vaddr + size <= v + filesz:
                return self.d[off + vaddr - v:off + vaddr - v + size]
        fail('address %#x not in file' % vaddr)

    def dyn(self):
        out = {}
        vaddr, off, size = self.dynamic
        for i in range(0, size, 16):
            tag, val = struct.unpack_from('<qQ', self.d, off + i)
            if tag == DT_NULL:
                break
            out[tag] = val
        return out


def sleb_stream(blob):
    pos = 0
    while pos < len(blob):
        value, shift = 0, 0
        while True:
            byte = blob[pos]
            pos += 1
            value |= (byte & 0x7f) << shift
            shift += 7
            if not byte & 0x80:
                break
        if byte & 0x40:
            value -= 1 << shift
        yield value


def aps2(blob):
    """Android packed relocations (bionic packed_reloc_iterator, RELA)."""
    if blob[:4] != b'APS2':
        fail('packed relocations without APS2 magic')
    s = sleb_stream(blob[4:])
    count = next(s)
    offset = next(s)
    info = addend = 0
    out = []
    while len(out) < count:
        size, flags = next(s), next(s)
        by_info, by_delta, by_addend, has_addend = flags & 1, flags & 2, flags & 4, flags & 8
        delta = next(s) if by_delta else 0
        if by_info:
            info = next(s)
        if has_addend and by_addend:
            addend += next(s)
        elif not has_addend:
            addend = 0
        for _ in range(size):
            offset += delta if by_delta else next(s)
            if not by_info:
                info = next(s)
            if has_addend and not by_addend:
                addend += next(s)
            out.append((offset & (2**64 - 1), info & (2**64 - 1), addend))
    return out


def main():
    lib, folder = Path(sys.argv[1]), Path(sys.argv[2])
    elf = Elf(lib.read_bytes())
    meta = {'gap': set(), 'import': {}}
    for line in (folder / 'image.txt').read_text().splitlines():
        f = line.split()
        if f[0] in ('base', 'min_vaddr', 'span'):
            meta[f[0]] = int(f[1], 16)
        elif f[0] == 'gap':
            meta['gap'].add(int(f[1], 16))
        elif f[0] == 'import':
            meta['import'][f[1]] = int(f[2], 16)
        elif f[0] == 'counts':
            meta['counts'] = {f[i]: int(f[i + 1]) for i in range(1, len(f), 2)}
    image = (folder / 'image.bin').read_bytes()
    base, span = meta['base'], meta['span']
    if meta['min_vaddr'] != elf.min_vaddr or len(image) != span:
        fail('layout differs: min_vaddr %#x/%#x, span %#x/%#x' % (meta['min_vaddr'], elf.min_vaddr, len(image), span))
    bias = base - elf.min_vaddr

    expected = bytearray(span)
    for vaddr, off, filesz, memsz in elf.loads:
        start = vaddr - elf.min_vaddr
        expected[start:start + filesz] = elf.d[off:off + filesz]
    dyn = elf.dyn()
    symtab, strtab = dyn[DT_SYMTAB], dyn[DT_STRTAB]

    def symbol(index):
        name_off, _info, _other, shndx, value, _size = struct.unpack('<IBBHQQ', elf.read(symtab + 24 * index, 24))
        name = bytes(elf.read(strtab + name_off, 256)).split(b'\0')[0].decode()
        return name, shndx, value

    written = {}
    counts = {'relr': 0, 'packed': 0, 'rela': 0, 'jump_slot': 0, 'abs64': 0, 'imports': 0}

    def put(vaddr, value):
        where = vaddr - elf.min_vaddr
        if not 0 <= where <= span - 8:
            fail('relocation outside image at %#x' % vaddr)
        if where in written:
            fail('two relocations at %#x' % vaddr)
        written[where] = value & (2**64 - 1)
        expected[where:where + 8] = struct.pack('<Q', value & (2**64 - 1))

    def apply(offset, info, addend, kind):
        rtype, sym = info & 0xffffffff, info >> 32
        if rtype == R_RELATIVE:
            put(offset, bias + addend)
            return
        if rtype not in (R_ABS64, R_GLOB_DAT, R_JUMP_SLOT):
            fail('unexpected relocation type %d' % rtype)
        name, shndx, value = symbol(sym)
        if shndx:
            target = bias + value
        else:
            target = meta['import'].get(name)
            if not target:
                fail('import %s is not bound' % name)
            counts['imports'] += 1
        if rtype == R_ABS64:
            counts['abs64'] += 1
        if rtype == R_JUMP_SLOT:
            counts['jump_slot'] += 1
        put(offset, target + addend)

    relr_tags = [(a, b) for a, b in ((DT_RELR, DT_RELRSZ), (DT_ANDROID_RELR, DT_ANDROID_RELRSZ)) if a in dyn]
    if len(relr_tags) > 1:
        fail('both DT_RELR and DT_ANDROID_RELR')
    for tag, size_tag in relr_tags:
        relr = elf.read(dyn[tag], dyn[size_tag])
        where = 0
        for (entry,) in struct.iter_unpack('<Q', relr):
            if not entry & 1:
                where = entry
                put(where, struct.unpack_from('<Q', expected, where - elf.min_vaddr)[0] + bias)
                counts['relr'] += 1
                where += 8
            else:
                for bit in range(63):
                    if entry >> (bit + 1) & 1:
                        at = where + bit * 8
                        put(at, struct.unpack_from('<Q', expected, at - elf.min_vaddr)[0] + bias)
                        counts['relr'] += 1
                where += 63 * 8
    if DT_RELA in dyn:
        for offset, info, addend in struct.iter_unpack('<QQq', elf.read(dyn[DT_RELA], dyn[DT_RELASZ])):
            apply(offset, info, addend, 'rela')
            counts['rela'] += 1
    if DT_ANDROID_RELA in dyn:
        for offset, info, addend in aps2(elf.read(dyn[DT_ANDROID_RELA], dyn[DT_ANDROID_RELASZ])):
            apply(offset, info, addend, 'packed')
            counts['packed'] += 1
    if DT_JMPREL in dyn:
        for offset, info, addend in struct.iter_unpack('<QQq', elf.read(dyn[DT_JMPREL], dyn[DT_PLTRELSZ])):
            if info & 0xffffffff != R_JUMP_SLOT:
                fail('DT_JMPREL entry of type %d' % (info & 0xffffffff))
            apply(offset, info, addend, 'jmprel')

    for gap in meta['gap']:
        if any(expected[gap:gap + 4096]) or any(gap <= w < gap + 4096 for w in written):
            fail('unreadable page %#x holds image content' % gap)
        expected[gap:gap + 4096] = bytes(4096)
    if bytes(expected) != image:
        diffs = [i for i in range(span) if expected[i] != image[i]]
        fail('%d bytes differ, first at offset %#x (expected %#x, mapped %#x)' %
             (len(diffs), diffs[0], expected[diffs[0]], image[diffs[0]]))

    undefined = [n for n in meta['import']]
    loader = meta['counts']
    mine = {'relr': counts['relr'], 'packed': counts['packed'], 'rela': counts['rela'],
            'jump_slot': counts['jump_slot'], 'abs64': counts['abs64'], 'imports': counts['imports']}
    if any(loader[k] != v for k, v in mine.items()):
        fail('loader counts %s differ from %s' % (loader, mine))
    print('image of %#x bytes matches the file: %d RELR-relocated words, %d packed, %d RELA, %d jump slots, '
          '%d ABS64, %d import bindings for %d undefined symbols, %d relocated words, %d unmapped gap pages' %
          (span, counts['relr'], counts['packed'], counts['rela'], counts['jump_slot'], counts['abs64'],
           counts['imports'], len(undefined), len(written), len(meta['gap'])))


if __name__ == '__main__':
    main()
