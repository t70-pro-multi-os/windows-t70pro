# SPDX-License-Identifier: BSD-2-Clause-Patent
"""PDB files for the dump reader: symbol names, source lines and structure layouts.

Reads the MSF 7.00 container, the DBI stream with its module streams (procedures and C13 line
tables), the public symbols and the TPI stream. Formats: LLVM "The PDB File Format" and
microsoft-pdb's cvinfo.h.
"""
import bisect
import struct

MAGIC = b'Microsoft C/C++ MSF 7.00\r\n\x1aDS\0\0\0'
PROCEDURES = (0x110f, 0x1110, 0x1146, 0x1147)      # S_LPROC32, S_GPROC32 and their _ID forms
LEAF_SIZE = {0x8000: 1, 0x8001: 2, 0x8002: 2, 0x8003: 4, 0x8004: 4, 0x8009: 8, 0x800a: 8}


def _text(data, at):
    return data[at:data.index(b'\0', at)].decode('utf-8', 'replace')


def _number(data, at):
    """A CodeView numeric leaf: (value, offset behind it)."""
    value = struct.unpack_from('<H', data, at)[0]
    if value < 0x8000:
        return value, at + 2
    size = LEAF_SIZE[value]
    return int.from_bytes(data[at + 2:at + 2 + size], 'little'), at + 2 + size


class Pdb:
    def __init__(self, path, sections=None):
        """sections: where the image's sections lie, for the PDB of a second link of the same
        code whose data moved (set-symbols.py); a PDB of the image itself needs none."""
        self.data = data = open(path, 'rb').read()
        if data[:32] != MAGIC:
            raise ValueError(f'{path}: not an MSF 7.00 PDB')
        self.block, _, _, size, _, root = struct.unpack_from('<6I', data, 32)
        count = -(-size // self.block)
        directory = self._join(struct.unpack_from(f'<{count}I', data, root * self.block), size)
        streams = struct.unpack_from('<I', directory)[0]
        sizes = [s if s != 0xffffffff else 0 for s in struct.unpack_from(f'<{streams}I', directory, 4)]
        at, self.streams = 4 + 4 * streams, []
        for s in sizes:
            blocks = -(-s // self.block)
            self.streams.append((struct.unpack_from(f'<{blocks}I', directory, at), s))
            at += 4 * blocks
        self._names = self._types = self._lines = self._sources = None
        dbi = self.stream(3)
        (self.age, _, _, _, _, self.records, _, modules, contributions, section_map, sources, servers, _,
         optional, ec) = struct.unpack_from('<I HHHHHH 5I I II', dbi, 8)
        self.modules, at = [], 64
        while at < 64 + modules:
            stream, symbols, c11, c13 = struct.unpack_from('<HIII', dbi, at + 34)
            name = _text(dbi, at + 64)
            at += 64 + len(name.encode()) + 1
            at = (at + len(_text(dbi, at).encode()) + 1 + 3) & ~3
            self.modules.append((name, stream, symbols, c11, c13))
        debug = 64 + modules + contributions + section_map + sources + servers + ec
        header = struct.unpack_from('<H', dbi, debug + 10)[0] if optional >= 12 else 0xffff
        raw = self.stream(header) if header != 0xffff else b''
        self.sections = [struct.unpack_from('<I', raw, o + 12)[0] for o in range(0, len(raw), 40)]
        if sections and len(sections) == len(self.sections):
            self.sections = list(sections)

    def _join(self, blocks, size):
        return b''.join(self.data[b * self.block:(b + 1) * self.block] for b in blocks)[:size]

    def stream(self, index):
        return self._join(*self.streams[index]) if index < len(self.streams) else b''

    def identity(self):
        """GUID and age as the symbol server spells them."""
        info = self.stream(1)
        a, b, c = struct.unpack_from('<IHH', info, 12)
        return f'{a:08X}{b:04X}{c:04X}{info[20:28].hex().upper()}{self.age:x}'

    def rva(self, segment, offset):
        return self.sections[segment - 1] + offset if 0 < segment <= len(self.sections) else None

    def names(self):
        """Sorted [(rva, name, length or 0)]: procedures of the modules, then public symbols."""
        if self._names is None:
            found, separated = {}, []
            for _, stream, symbols, _, _ in self.modules:
                data = self.stream(stream)[:symbols] if stream != 0xffff else b''
                at = 4
                while at + 4 <= len(data):
                    size, kind = struct.unpack_from('<HH', data, at)
                    if kind in PROCEDURES:
                        length, _, _, _, offset, segment = struct.unpack_from('<5IH', data, at + 16)
                        rva = self.rva(segment, offset)
                        if rva is not None:
                            found[rva] = (_text(data, at + 39), length)
                    elif kind == 0x1132:                    # S_SEPCODE: a part the linker moved away
                        length, _, offset, parent, segment, parent_segment = struct.unpack_from('<4IHH', data, at + 12)
                        separated.append((self.rva(segment, offset), length, self.rva(parent_segment, parent)))
                    at += size + 2
            data, at = self.stream(self.records), 0
            while at + 4 <= len(data):
                size, kind = struct.unpack_from('<HH', data, at)
                if kind == 0x110e:                          # S_PUB32
                    offset, segment = struct.unpack_from('<IH', data, at + 8)
                    rva = self.rva(segment, offset)
                    if rva is not None:
                        found.setdefault(rva, (_text(data, at + 14), 0))
                at += size + 2
            for rva, length, parent in separated:
                if rva is not None and parent in found:
                    found[rva] = (found[parent][0] + '<moved part>', length)
            self._names = sorted((rva, name, length) for rva, (name, length) in found.items())
        return self._names

    def _strings(self):
        """The /names string table."""
        info = self.stream(1)
        size = struct.unpack_from('<I', info, 28)[0]
        names, at = info[32:32 + size], 32 + size
        count, _, present = struct.unpack_from('<III', info, at)
        at += 12 + 4 * present
        at += 4 + 4 * struct.unpack_from('<I', info, at)[0]
        for i in range(count):
            key, value = struct.unpack_from('<II', info, at + 8 * i)
            if _text(names, key) == '/names':
                return self.stream(value)[12:]
        return b''

    def lines(self):
        """Sorted [(rva, file, line)] from the C13 line tables of all modules."""
        if self._lines is None:
            strings, out = self._strings(), []
            for _, stream, symbols, c11, c13 in self.modules:
                data = self.stream(stream)[symbols + c11:symbols + c11 + c13] if stream != 0xffff else b''
                parts, at = {}, 0
                while at + 8 <= len(data):
                    kind, size = struct.unpack_from('<II', data, at)
                    parts.setdefault(kind, []).append(data[at + 8:at + 8 + size])
                    at += 8 + ((size + 3) & ~3)
                files = b''.join(parts.get(0xf4, []))
                for part in parts.get(0xf2, []):
                    offset, segment, flags, _ = struct.unpack_from('<IHHI', part)
                    base, at = self.rva(segment, offset), 12
                    while at + 12 <= len(part) and base is not None:
                        file, count, size = struct.unpack_from('<III', part, at)
                        name = _text(strings, struct.unpack_from('<I', files, file)[0])
                        for i in range(count):
                            delta, line = struct.unpack_from('<II', part, at + 12 + 8 * i)
                            out.append((base + delta, name, line & 0xffffff))
                        at += size
            self._lines = sorted(out)
            self._line_starts = [entry[0] for entry in self._lines]
        return self._lines

    def line(self, rva, start):
        """(file, line) of the code at rva in the function that begins at start, or None."""
        lines = self.lines()
        i = bisect.bisect_right(self._line_starts, rva) - 1
        return lines[i][1:] if i >= 0 and lines[i][0] >= start else None

    def _load_types(self):
        if self._types is None:
            data = self.stream(2)
            at, first = struct.unpack_from('<I', data, 4)[0], struct.unpack_from('<I', data, 8)[0]
            self._types, self._first, self._tpi, self._defined = [], first, data, {}
            while at + 4 <= len(data):
                size, kind = struct.unpack_from('<HH', data, at)
                self._types.append(at)
                if kind in (0x1504, 0x1505, 0x1506) and not struct.unpack_from('<H', data, at + 6)[0] & 0x80:
                    _, name = _number(data, at + (20 if kind != 0x1506 else 12))
                    self._defined[_text(data, name)] = struct.unpack_from('<I', data, at + 8)[0]
                elif kind == 0x1507 and not struct.unpack_from('<H', data, at + 6)[0] & 0x80:   # LF_ENUM
                    self._defined[_text(data, at + 16)] = struct.unpack_from('<I', data, at + 12)[0]
                at += size + 2

    def type_name(self, index):
        """The name of the structure or union with this type index, or None."""
        self._load_types()
        at = self._types[index - self._first] if self._first <= index < self._first + len(self._types) else None
        kind = struct.unpack_from('<H', self._tpi, at + 2)[0] if at is not None else 0
        if kind not in (0x1504, 0x1505, 0x1506):
            return None
        return _text(self._tpi, _number(self._tpi, at + (20 if kind != 0x1506 else 12))[1])

    def fields(self, structure):
        """{member: (offset, type index)} of a structure or union, {name: (value, 0)} of an
        enumeration, {} if the PDB has no such type."""
        self._load_types()
        out, index, data = {}, self._defined.get(structure), self._tpi
        while index:
            at = self._types[index - self._first]
            end, at, index = at + 2 + struct.unpack_from('<H', data, at)[0], at + 4, None
            while at < end:
                if data[at] >= 0xf0:                        # padding
                    at += data[at] & 15
                    continue
                kind = struct.unpack_from('<H', data, at)[0]
                if kind == 0x150d:                          # LF_MEMBER
                    kind_index = struct.unpack_from('<I', data, at + 4)[0]
                    offset, name = _number(data, at + 8)
                    out.setdefault(_text(data, name), (offset, kind_index))
                    at = data.index(b'\0', name) + 1
                elif kind == 0x1502:                        # LF_ENUMERATE
                    value, name = _number(data, at + 4)
                    out.setdefault(_text(data, name), (value, 0))
                    at = data.index(b'\0', name) + 1
                elif kind == 0x1404:                        # LF_INDEX: the list continues
                    index = struct.unpack_from('<I', data, at + 4)[0]
                    break
                else:
                    break
        return out
