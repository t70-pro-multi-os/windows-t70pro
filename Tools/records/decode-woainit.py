#!/usr/bin/env python3
"""Decode the MtkUfs MtkInit / MtkFindAdapter REG_BINARY values from WOA-devices.txt."""
import re, struct, sys
from pathlib import Path
text = Path(sys.argv[1]).read_text(errors='replace')
src = Path(sys.argv[2]).read_text().splitlines() if len(sys.argv) > 2 else []
regs = [0x00,0x08,0x18,0x20,0x24,0x30,0x34,0x38,0x3c,0x40,0x44,0x48,0x50,0x54,0x58,0x60,0x70,0x74,0x78,0x80]
names = ['CAP','VER','AHIT','IS','IE','HCS','HCE','UECPA','UECDL','UECN','UECT','UECDME',
         'UTRLBA','UTRLBAU','UTRLDBR','UTRLRSR','UTMRLBA','UTMRLBAU','UTMRLDBR','UTMRLRSR']
stages = ['Stopped','Starting','Nop','Capacity','Ready','GptHeader','GptEntries']
f = re.search(r'MtkFindAdapter\s+REG_BINARY\s+([0-9A-Fa-f]+)', text)
if f:
    fb = bytes.fromhex(f.group(1))
    v, reason = struct.unpack_from('<II', fb, 0)
    print(f'FindAdapter v{v} reason {reason}')
    if v >= 2 and len(fb) >= 64 + 40:
        h = struct.unpack_from('<4I', fb, 64)
        hce, hcs, is_, ahit, utrl, bootms = struct.unpack_from('<6I', fb, 80)
        print(f'  handoff {[hex(x) for x in h]} HCE {hce:#x} HCS {hcs:#x} IS {is_:#x} AHIT {ahit:#x} UTRLBA {utrl:#x} at {bootms} ms after boot')
m = re.search(r'MtkInit\s+REG_BINARY\s+([0-9A-Fa-f]+)', text)
if not m:
    sys.exit('no MtkInit value')
b = bytes.fromhex(m.group(1))
ver, count, writes, busy, nodev, _ = struct.unpack_from('<6I', b, 0)
print(f'version {ver} events {count} writes {writes} busy {busy} nodevice {nodev}')
r = struct.unpack_from('<20I', b, 24)
print('registers at newest event:')
for o, n, v in zip(regs, names, r):
    print(f'  {o:#04x} {n:9s} {v:#010x}')
slots = 16
for i in range(max(0, count - slots), count):
    line, stage, status, value, ms = struct.unpack_from('<HBBII', b, 24 + 80 + (i % slots) * 12)
    code = src[line - 1].strip() if 0 < line <= len(src) else ''
    st = stages[stage] if stage < len(stages) else stage
    print(f'#{i:3d} {ms:>8} ms line {line:5d} stage {st:8} status {status:3d} value {value:#010x}  {code[:110]}')
