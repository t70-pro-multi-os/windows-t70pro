#!/usr/bin/env python3
"""Print T70-progress.txt with each MtkUfs REG_BINARY record decoded in place.
   decode-progress.py T70-progress.txt [MtkUfs-<ver>-Driver.c]"""
import re, struct, sys
from pathlib import Path

raw = Path(sys.argv[1]).read_bytes()
for enc in ('utf-8', 'cp949', 'latin-1'):
    try:
        text = raw.decode(enc)
        break
    except UnicodeDecodeError:
        pass
src = Path(sys.argv[2]).read_text().splitlines() if len(sys.argv) > 2 else []
stages = ['Stopped', 'Starting', 'Nop', 'Capacity', 'Ready']


def find_adapter(b):
    v, reason = struct.unpack_from('<II', b, 0)
    out = f'FindAdapter v{v} reason {reason}'
    if v >= 2 and len(b) >= 104:
        h = struct.unpack_from('<4I', b, 64)
        hce, hcs, is_, ahit, utrl, ms = struct.unpack_from('<6I', b, 80)
        out += (f' handoff {[hex(x) for x in h]} HCE {hce:#x} HCS {hcs:#x} IS {is_:#x}'
                f' AHIT {ahit:#x} UTRLBA {utrl:#x} at {ms} ms')
    return out


def init(b, last):
    ver, count, writes, busy, nodev, _ = struct.unpack_from('<6I', b, 0)
    r = struct.unpack_from('<20I', b, 24)
    out = [f'T70Init v{ver} events {count} writes {writes} busy {busy} nodevice {nodev}'
           f' | HCS {r[5]:#x} HCE {r[6]:#x} IS {r[3]:#x} UTRLDBR {r[14]:#x}']
    for i in range(max(last, count - 16), count):
        line, stage, status, value, ms = struct.unpack_from('<HBBII', b, 104 + (i % 16) * 12)
        code = src[line - 1].strip() if 0 < line <= len(src) else ''
        st = stages[stage] if stage < len(stages) else stage
        out.append(f'    #{i:3d} {ms:>8} ms line {line:5d} {st:8} status {status:3d} value {value:#010x}  {code[:90]}')
    return out, count


seen = 0
for line in text.splitlines():
    m = re.search(r'(T70FindAdapter|T70Init)\s+REG_BINARY\s+([0-9A-Fa-f]+)', line)
    if not m:
        if line.strip():
            print(line.rstrip())
        continue
    b = bytes.fromhex(m.group(2))
    if m.group(1) == 'T70FindAdapter':
        print('  ' + find_adapter(b))
    else:
        lines, seen = init(b, seen)
        print('  ' + '\n'.join(lines))
