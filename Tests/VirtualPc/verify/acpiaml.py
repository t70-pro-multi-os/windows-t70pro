# SPDX-License-Identifier: BSD-2-Clause-Patent
"""ACPI machine language, as far as an inventory of the namespace needs it.

objects(tables) walks the definition blocks (DSDT first, then the SSDTs) and returns the devices,
processors, thermal zones and power resources with their named objects (_HID, _UID, _STA, _CRS,
...). resources(buffer) decodes a resource template. Encodings: ACPI 6.5, chapters 20 and 6.4.
"""
import struct

KINDS = {0x82: 'Device', 0x83: 'Processor', 0x84: 'PowerResource', 0x85: 'ThermalZone'}
# Operands of the expression opcodes that may stand in module-level code:
# t term, s target or name, b byte, w word, d dword, p package to its end.
TERMS = {0x70: 'ts', 0x71: 's', 0x72: 'tts', 0x73: 'tts', 0x74: 'tts', 0x75: 's', 0x76: 's', 0x77: 'tts', 0x78: 'ttss',
         0x79: 'tts', 0x7a: 'tts', 0x7b: 'tts', 0x7c: 'tts', 0x7d: 'tts', 0x7e: 'tts', 0x7f: 'tts', 0x80: 'ts', 0x81: 'ts',
         0x82: 'ts', 0x83: 't', 0x84: 'tts', 0x85: 'tts', 0x86: 'st', 0x87: 's', 0x88: 'tts', 0x89: 'tbtbtt', 0x8e: 's',
         0x90: 'tt', 0x91: 'tt', 0x92: 't', 0x93: 'tt', 0x94: 'tt', 0x95: 'tt', 0x96: 'ts', 0x97: 'ts', 0x98: 'ts',
         0x99: 'ts', 0x9c: 'tts', 0x9d: 'ts', 0x9e: 'ttts', 0xa2: 'p', 0xa3: '', 0xa4: 't', 0xa5: '', 0x9f: '', 0xcc: ''}
EXTENDED = {0x12: 'ss', 0x21: 't', 0x22: 't', 0x23: 'sw', 0x24: 's', 0x25: 'st', 0x26: 's', 0x27: 's', 0x28: 'ts',
            0x29: 'ts', 0x30: '', 0x31: '', 0x32: 'bdt', 0x33: ''}


class Unknown(Exception):
    """An encoding this reader does not follow."""


class Object:
    def __init__(self, kind, path, table):
        self.kind, self.path, self.table, self.names, self.exact = kind, path, table, {}, True

    def hid(self):
        return eisa(self.names.get('_HID'))


def eisa(value):
    """A _HID or _CID value as text: strings as they are, integers as compressed EISA IDs."""
    if isinstance(value, int):
        v = struct.unpack('>I', struct.pack('<I', value & 0xffffffff))[0]
        return ''.join(chr(0x40 + (v >> s & 31)) for s in (26, 21, 16)) + f'{v & 0xffff:04X}'
    if isinstance(value, list):
        return ' '.join(eisa(v) for v in value)
    return value if isinstance(value, str) else None


class Reader:
    def __init__(self, data, table, found, notes):
        self.data, self.table, self.found, self.notes = data, table, found, notes

    def package(self, at):
        """(end of the package, offset behind the length)."""
        lead = self.data[at]
        count, length = lead >> 6, lead & (0x3f if lead < 0x40 else 0x0f)
        for i in range(count):
            length |= self.data[at + 1 + i] << (4 + 8 * i)
        if not length or at + length > len(self.data):
            raise Unknown(f'package length at {at:#x}')
        return at + length, at + 1 + count

    def name(self, at, scope):
        """(absolute path, offset behind the name string)."""
        data, path = self.data, list(scope)
        if data[at] == 0x5c:
            path, at = [], at + 1
        while data[at] == 0x5e:
            path, at = path[:-1], at + 1
        count = 1
        if data[at] == 0x2e:
            count, at = 2, at + 1
        elif data[at] == 0x2f:
            count, at = data[at + 1], at + 2
        elif data[at] == 0:
            return path, at + 1
        for i in range(count):
            segment = data[at + 4 * i:at + 4 * i + 4]
            if len(segment) < 4 or not all(c == 0x5f or 0x41 <= c <= 0x5a or (0x30 <= c <= 0x39 and j) for j, c in enumerate(segment)):
                raise Unknown(f'name at {at:#x}')
            path.append(segment.decode())
        return path, at + 4 * count

    def value(self, at, scope):
        """(data object as a Python value, offset behind it)."""
        data, op = self.data, self.data[at]
        if op in (0x00, 0x01):
            return op, at + 1
        if op == 0xff:
            return 0xffffffffffffffff, at + 1
        if op in (0x0a, 0x0b, 0x0c, 0x0e):
            size = {0x0a: 1, 0x0b: 2, 0x0c: 4, 0x0e: 8}[op]
            return int.from_bytes(data[at + 1:at + 1 + size], 'little'), at + 1 + size
        if op == 0x0d:
            end = data.index(b'\0', at + 1)
            return data[at + 1:end].decode('latin1'), end + 1
        if op == 0x11:                                      # Buffer (size) {bytes}
            end, at = self.package(at + 1)
            _, at = self.value(at, scope)
            return bytes(data[at:end]), end
        if op == 0x12:                                      # Package (count) {elements}
            end, at = self.package(at + 1)
            at, items = at + 1, []
            while at < end:
                item, at = self.value(at, scope)
                items.append(item)
            return items, end
        if op == 0x13:
            return 'package', self.package(at + 1)[0]
        path, at = self.name(at, scope)
        return '\\' + '.'.join(path), at

    def term(self, at, scope):
        """Offset behind one expression."""
        data, op = self.data, self.data[at]
        if 0x60 <= op <= 0x6e:
            return at + 1
        shape, at = (EXTENDED.get(data[at + 1]), at + 2) if op == 0x5b else (TERMS.get(op), at + 1)
        if shape is None:
            return self.value(at - 1, scope)[1] if op != 0x5b else self._unknown(at - 2)
        for operand in shape:
            if operand == 't':
                at = self.term(at, scope)
            elif operand == 's':
                at = at + 1 if data[at] == 0 else self.term(at, scope)
            elif operand == 'p':
                at = self.package(at)[0]
            else:
                at += {'b': 1, 'w': 2, 'd': 4}[operand]
        return at

    def _unknown(self, at):
        raise Unknown(f'opcode {self.data[at]:#04x} {self.data[at + 1]:#04x} at {at:#x}')

    def terms(self, at, end, scope, owner):
        """The objects of one scope. owner: the Object the names of this scope belong to."""
        data = self.data
        while at < end:
            start, op = at, data[at]
            try:
                if op == 0x10:                              # Scope
                    stop, at = self.package(at + 1)
                    path, at = self.name(at, scope)
                    self.terms(at, stop, path, next((o for o in self.found if o.path == path), None))
                    at = stop
                elif op == 0x08:                            # Name
                    path, at = self.name(at + 1, scope)
                    value, at = self.value(at, scope)
                    if owner and path[:-1] == owner.path:
                        owner.names[path[-1]] = value
                elif op == 0x14:                            # Method
                    stop, at = self.package(at + 1)
                    path, at = self.name(at, scope)
                    if owner and path[:-1] == owner.path:
                        owner.names[path[-1]] = 'method'
                    at = stop
                elif op == 0x5b and data[at + 1] in KINDS:
                    stop, at = self.package(at + 2)
                    path, at = self.name(at, scope)
                    child = Object(KINDS[data[start + 1]], path, self.table)
                    self.found.append(child)
                    self.terms(at + {0x83: 6, 0x84: 3}.get(data[start + 1], 0), stop, path, child)
                    at = stop
                elif op == 0x5b and data[at + 1] == 0x80:   # OperationRegion
                    _, at = self.name(at + 2, scope)
                    at = self.term(self.term(at + 1, scope), scope)
                elif op == 0x5b and data[at + 1] in (0x81, 0x86, 0x87):     # Field, IndexField, BankField
                    at = self.package(at + 2)[0]
                elif op == 0x5b and data[at + 1] in (0x01, 0x02):           # Mutex, Event
                    at = self.name(at + 2, scope)[1] + (data[at + 1] == 0x01)
                elif op == 0x5b and data[at + 1] == 0x13:   # CreateField
                    at = self.name(self.term(self.term(self.term(at + 2, scope), scope), scope), scope)[1]
                elif op == 0x06:                            # Alias
                    at = self.name(self.name(at + 1, scope)[1], scope)[1]
                elif op == 0x15:                            # External
                    at = self.name(at + 1, scope)[1] + 2
                elif op in (0x8a, 0x8b, 0x8c, 0x8d, 0x8f):  # Create{DWord,Word,Byte,Bit,QWord}Field
                    at = self.name(self.term(self.term(at + 1, scope), scope), scope)[1]
                elif op == 0xa0:                            # If: its objects exist when the condition holds
                    stop, at = self.package(at + 1)
                    self.terms(self.term(at, scope), stop, scope, owner)
                    at = stop
                elif op == 0xa1:                            # Else
                    stop, at = self.package(at + 1)
                    self.terms(at, stop, scope, owner)
                    at = stop
                else:
                    at = self.term(at, scope)
            except (Unknown, IndexError, ValueError) as error:
                # Not followed: look for the device definitions in the rest of this scope by their opcode.
                self.notes.append(f'{self.table}: {error}, the rest of \\{".".join(scope)} was searched for devices only')
                while True:
                    start = data.find(b'\x5b\x82', start + 1, end)
                    if start < 0:
                        return
                    try:
                        stop, at = self.package(start + 2)
                        path, at = self.name(at, scope)
                    except (Unknown, IndexError):
                        continue
                    child = Object('Device', path, self.table)
                    child.exact = False
                    self.found.append(child)
                    self.terms(at, min(stop, end), path, child)
                    start = stop - 1


def objects(tables):
    """([Object], [notes]) of the definition blocks [(name, bytes)]."""
    found, notes = [], []
    for name, table in tables:
        Reader(table, name, found, notes).terms(36, struct.unpack_from('<I', table, 4)[0], [], None)
    return found, notes


def resources(template):
    """A resource template as [(kind, text, first, last)]; first/last are numbers for memory and interrupts."""
    out, at = [], 0
    while at < len(template):
        tag = template[at]
        if tag & 0x80:
            size = struct.unpack_from('<H', template, at + 1)[0]
            body, at, start = template[at + 3:at + 3 + size], at + 3 + size, at
        else:
            size = tag & 7
            body, at, start, tag = template[at + 1:at + 1 + size], at + 1 + size, at, tag >> 3
        if tag == 0x0f:                                     # end tag
            break
        if tag == 0x86 and size >= 9:
            base, length = struct.unpack_from('<II', body, 1)
            out.append(('memory', f'memory {base:#x}-{base + length - 1:#x}', base, base + length - 1))
        elif tag in (0x87, 0x88, 0x8a) and size >= {0x87: 23, 0x88: 13, 0x8a: 43}[tag]:      # DWord, Word, QWord address space
            low, high = struct.unpack_from(*{0x87: ('<II', body, 7), 0x88: ('<HH', body, 5), 0x8a: ('<QQ', body, 11)}[tag])
            kind = {0: 'memory', 1: 'port', 2: 'bus'}.get(body[0], 'range')
            out.append((kind, f'{kind} {low:#x}-{high:#x}', low, high))
        elif tag == 0x89 and size >= 2:
            flags = body[0]
            mode = f'{"edge" if flags & 2 else "level"} {"low" if flags & 4 else "high"} {"shared" if flags & 8 else "exclusive"}' \
                + (' wake' if flags & 16 else '')
            for number in struct.unpack_from(f'<{body[1]}I', body, 2):
                out.append(('interrupt', f'interrupt {number} {mode}', number, number))
        elif tag == 0x8c and size >= 20:
            kind, flags = body[1], struct.unpack_from('<H', body, 4)[0]
            pins, _, source = struct.unpack_from('<HBH', body, 11)
            numbers = [struct.unpack_from('<H', template, start + o)[0] for o in range(pins, source, 2)]
            name = template[start + source:template.index(b'\0', start + source)].decode('latin1')
            mode = f' {"edge" if flags & 1 else "level"} {("high", "low", "both", "?")[flags >> 1 & 3]}' if kind == 0 else ''
            out.append(('gpio', f'gpio {"interrupt" if kind == 0 else "io"} pin {",".join(map(str, numbers))}{mode} on {name}', None, None))
        elif tag == 0x8e and size >= 9:
            bus, length = body[2], struct.unpack_from('<H', body, 7)[0]
            name = body[9 + length:].split(b'\0')[0].decode('latin1')
            if bus == 1 and length >= 6:
                speed, address = struct.unpack_from('<IH', body, 9)
                out.append(('i2c', f'i2c address {address:#x} {speed} Hz on {name}', None, None))
            else:
                out.append(('serial', f'{ {2: "spi", 3: "uart"}.get(bus, f"serial bus {bus}")} on {name}', None, None))
        else:
            out.append(('other', f'vendor data ({size} bytes)' if tag in (0x0e, 0x84) else f'descriptor {tag:#04x} ({size} bytes)', None, None))
    return out
