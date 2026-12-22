# SPDX-License-Identifier: BSD-2-Clause-Patent
"""PE images for the dump reader: identity, CodeView record and the ARM64 unwinder.

The unwinder follows Microsoft's "ARM64 exception handling" (packed .pdata records and
.xdata unwind codes, the same data RtlVirtualUnwind uses).
"""
import bisect
import struct


class Image:
    """A PE image, read through read(rva, size) (a file or mapped memory)."""

    def __init__(self, read, name=''):
        self.read, self.name = read, name
        pe = self.u32(0x3c)
        if self.read(0, 2) != b'MZ' or self.read(pe, 4) != b'PE\0\0':
            raise ValueError(f'{name}: not a PE image')
        self.machine, sections, self.timestamp = struct.unpack('<HHI', self.read(pe + 4, 8))
        optional = pe + 24
        self.base = struct.unpack('<Q', self.read(optional + 24, 8))[0]
        self.size, _, self.checksum = struct.unpack('<III', self.read(optional + 56, 12))
        self.directories = [struct.unpack('<II', self.read(optional + 112 + 8 * i, 8)) for i in range(16)]
        table = optional + struct.unpack('<H', self.read(pe + 20, 2))[0]
        self.sections = []
        for i in range(sections):
            raw = self.read(table + 40 * i, 40)
            name, vsize, va, rsize, rptr = struct.unpack_from('<8sIIII', raw)
            self.sections.append((name.rstrip(b'\0').decode('latin1'), va, vsize, rptr, rsize,
                                  struct.unpack_from('<I', raw, 36)[0]))
        start, size = self.directories[3]
        data = self.read(start, size) if self.machine == 0xaa64 else b''
        self.pdata = [struct.unpack_from('<II', data, o) for o in range(0, len(data) - 7, 8)]
        self.pdata = sorted(e for e in self.pdata if e[0])
        self._starts = [e[0] for e in self.pdata]

    @classmethod
    def file(cls, path):
        data = open(path, 'rb').read()
        pe = struct.unpack_from('<I', data, 0x3c)[0]
        count, optional = struct.unpack_from('<H', data, pe + 6)[0], struct.unpack_from('<H', data, pe + 20)[0]
        headers = struct.unpack_from('<I', data, pe + 24 + 60)[0]
        maps = [(0, headers, 0, headers)]
        for i in range(count):
            vsize, va, rsize, rptr = struct.unpack_from('<IIII', data, pe + 24 + optional + 40 * i + 8)
            maps.append((va, max(vsize, rsize), rptr, rsize))

        def read(rva, size):
            for va, vsize, rptr, rsize in maps:
                if va <= rva < va + vsize:
                    part = data[rptr + rva - va:rptr + min(rva - va + size, rsize)] if rva - va < rsize else b''
                    return part + bytes(min(size, va + vsize - rva) - len(part))
            return b''
        return cls(read, str(path))

    def u32(self, rva):
        data = self.read(rva, 4)
        return struct.unpack('<I', data)[0] if len(data) == 4 else 0

    def key(self):
        """The folder name a symbol server uses for this image."""
        return f'{self.timestamp:08X}{self.size:x}'

    def codeview(self):
        """(pdb name, GUID and age as the symbol server spells them) or None."""
        start, size = self.directories[6]
        for o in range(0, size, 28):
            kind, length, rva = struct.unpack_from('<III', self.read(start + o, 28), 12)
            record = self.read(rva, length) if kind == 2 else b''
            if record[:4] == b'RSDS':
                a, b, c = struct.unpack_from('<IHH', record, 4)
                name = record[24:].split(b'\0')[0].decode('latin1').replace('\\', '/').rsplit('/', 1)[-1]
                return name, f'{a:08X}{b:04X}{c:04X}{record[12:20].hex().upper()}{struct.unpack_from("<I", record, 20)[0]:x}'
        return None

    def function(self, rva):
        """(start, length, unwind word) of the function with unwind data that holds rva, or None."""
        i = bisect.bisect_right(self._starts, rva) - 1
        if i < 0:
            return None
        start, word = self.pdata[i]
        length = (word >> 2 & 0x7ff) * 4 if word & 3 else (self.u32(word) & 0x3ffff) * 4
        return (start, length, word) if rva < start + length else None

    def section(self, rva):
        return next((s for s in self.sections if s[1] <= rva < s[1] + max(s[2], s[4])), None)


def canonical(address):
    """A kernel or user address without pointer authentication bits."""
    return address | 0xffff000000000000 if address >> 55 & 1 else address & 0xffffffffffff


SIZES = ((0xc0, 1), (0xe0, 2), (0xe1, 4), (0xe2, 1), (0xe3, 2), (0xe7, 1), (0xe8, 3), (0xf8, 1), (0xf9, 2),
         (0xfa, 3), (0xfb, 4), (0xfc, 5), (0x100, 1))


def _codes(data, index):
    """The unwind codes from index to the end code: (bytes of the code, ...)."""
    out = []
    while index < len(data):
        size = next(n for limit, n in SIZES if data[index] < limit)
        code = data[index:index + size]
        index += size
        if code[0] in (0xe4, 0xe5):
            break
        out.append(code)
    return out


class Unwinder:
    """One step up the stack. regs: pc, sp, fp, lr and x19..x28; read(address, size) -> bytes or None."""

    def __init__(self, read, trap_frame):
        self.mem, self.trap = read, trap_frame

    def u64(self, address):
        data = self.mem(address, 8)
        if not data or len(data) < 8:
            raise LookupError(f'stack memory at {address:#x} is not in the dump')
        return struct.unpack('<Q', data)[0]

    def step(self, image, rva, regs):
        """Returns the caller's registers and how they were found, or raises LookupError."""
        regs, entry = dict(regs), image.function(rva) if image else None
        if image is None:
            # No image: the frame record that every Windows ARM64 function with a frame keeps.
            fp = regs['fp']
            regs.update(fp=self.u64(fp), pc=canonical(self.u64(fp + 8)), sp=fp + 16)
            return regs, 'frame chain'
        if entry is None:
            regs['pc'] = canonical(regs['lr'])
            return regs, 'leaf'
        start, length, word = entry
        exact = False
        if word & 3:
            self._packed(word, rva - start, regs)
        else:
            exact = self._xdata(image, word, rva - start, regs)
        if not exact:
            regs['pc'] = canonical(regs['lr'])
        return regs, 'trap frame' if exact else 'unwind data'

    def _packed(self, word, offset, regs):
        regf, regi, home, cr, frame = word >> 13 & 7, word >> 16 & 15, word >> 20 & 1, word >> 21 & 3, (word >> 23) * 16
        if not offset:
            return
        ints = regi * 8 + (8 if cr == 1 else 0)
        saved = (ints + (regf * 8 + 8 if regf else 0) + 64 * home + 15) & ~15
        sp = regs['sp']
        if cr in (2, 3):                                    # set_fp, save_fplr_x: sp may be below the record
            sp = regs['fp']
            regs['fp'], regs['lr'] = self.u64(sp), self.u64(sp + 8)
        sp += frame - saved
        for i in range(regi):
            regs[f'x{19 + i}'] = self.u64(sp + 8 * i)
        if cr == 1:
            regs['lr'] = self.u64(sp + ints - 8)
        regs['sp'] = sp + saved

    def _xdata(self, image, xdata, offset, regs):
        head = image.u32(xdata)
        length, single, epilogs, words = (head & 0x3ffff) * 4, head >> 21 & 1, head >> 22 & 31, head >> 27
        at = xdata + 4
        if not epilogs and not words:
            epilogs, words = image.u32(at) & 0xffff, image.u32(at) >> 16 & 0xff
            at += 4
        scopes = [(length, epilogs)] if single else [
            ((image.u32(at + 4 * i) & 0x3ffff) * 4, image.u32(at + 4 * i) >> 22) for i in range(epilogs)]
        data = image.read(at + (0 if single else 4 * epilogs), words * 4)
        # A fragment without a prologue starts with end_c and then lists the prologue of its function.
        fragment = data[:1] == b'\xe5'
        codes = _codes(data, 1 if fragment else 0)
        skip = 0 if fragment else max(0, len(codes) - offset // 4)
        for begin, index in scopes:
            epilog = _codes(data, index)
            if single:
                begin = length - 4 * len(epilog) - 4
            if begin <= offset < begin + 4 * len(epilog) + 4:
                codes, skip = epilog, (offset - begin) // 4
        return self._run(codes[skip:], regs)

    def _run(self, codes, regs):
        """Undo the prologue. Returns True when the frame holds an exact pc (trap, machine frame, context)."""
        sp, pairs = regs['sp'], 0

        def restore(first, count, at):
            for i in range(count):
                regs[f'x{first + i}'] = self.u64(at + 8 * i)

        for code in codes:
            op = code[0]
            wide = (op << 8 | code[1]) if len(code) > 1 else 0
            if op < 0x20:                                   # alloc_s
                sp += (op & 31) * 16
            elif op < 0x40:                                 # save_r19r20_x
                restore(19, 2 + 2 * pairs, sp)
                sp, pairs = sp + (op & 31) * 8, 0
            elif op < 0x80:                                 # save_fplr
                regs['fp'], regs['lr'] = self.u64(sp + (op & 63) * 8), self.u64(sp + (op & 63) * 8 + 8)
            elif op < 0xc0:                                 # save_fplr_x
                regs['fp'], regs['lr'] = self.u64(sp), self.u64(sp + 8)
                sp += ((op & 63) + 1) * 8
            elif op < 0xc8:                                 # alloc_m
                sp += (wide & 0x7ff) * 16
            elif op < 0xd0:                                 # save_regp, save_regp_x
                extra = op >= 0xcc
                restore(19 + (wide >> 6 & 15), 2 + 2 * pairs, sp if extra else sp + (wide & 63) * 8)
                sp, pairs = sp + ((wide & 63) + 1) * 8 * extra, 0
            elif op < 0xd4:                                 # save_reg
                restore(19 + (wide >> 6 & 15), 1, sp + (wide & 63) * 8)
            elif op < 0xd6:                                 # save_reg_x
                restore(19 + (wide >> 5 & 15), 1, sp)
                sp += ((wide & 31) + 1) * 8
            elif op < 0xd8:                                 # save_lrpair
                restore(19 + 2 * (wide >> 6 & 7), 1, sp + (wide & 63) * 8)
                regs['lr'] = self.u64(sp + (wide & 63) * 8 + 8)
            elif op < 0xdc:                                 # save_fregp, save_fregp_x
                sp, pairs = sp + ((wide & 63) + 1) * 8 * (op >= 0xda), 0
            elif op == 0xde:                                # save_freg_x
                sp += ((wide & 31) + 1) * 8
            elif op == 0xe0:                                # alloc_l
                sp += int.from_bytes(code[1:], 'big') * 16
            elif op == 0xe1:                                # set_fp
                sp = regs['fp']
            elif op == 0xe2:                                # add_fp
                sp = regs['fp'] - code[1] * 8
            elif op == 0xe6:                                # save_next
                pairs += 1
            elif op == 0xe7:                                # save_any_reg
                pre, pair, kind, scale = code[1] >> 5 & 1, code[1] >> 6 & 1, code[2] >> 6, code[2] & 63
                at = sp if pre else sp + scale * (16 if kind == 2 and pair else 8)
                if kind == 0:
                    for i in range(1 + pair):
                        name = {29: 'fp', 30: 'lr'}.get((code[1] & 31) + i, f'x{(code[1] & 31) + i}')
                        regs[name] = self.u64(at + 8 * i)
                sp += (scale + 1) * 16 * pre
            elif op == 0xe8:                                # trap frame
                for name, field in (('fp', 'Fp'), ('lr', 'Lr'), ('pc', 'Pc'), ('sp', 'Sp')):
                    regs[name] = self.u64(sp + self.trap[field])
                regs['pc'], regs['trap'] = canonical(regs['pc']), sp
                return True
            elif op == 0xe9:                                # machine frame
                regs['sp'], regs['pc'] = self.u64(sp), canonical(self.u64(sp + 8))
                return True
            elif op == 0xea:                                # context record
                for i in range(19, 29):
                    regs[f'x{i}'] = self.u64(sp + 8 + 8 * i)
                regs.update(fp=self.u64(sp + 0xf0), lr=self.u64(sp + 0xf8), pc=canonical(self.u64(sp + 0x108)))
                regs['sp'] = self.u64(sp + 0x100)
                return True
            elif op == 0xfc:                                # pac_sign_lr
                regs['lr'] = canonical(regs['lr'])
        regs['sp'] = sp
        return False
