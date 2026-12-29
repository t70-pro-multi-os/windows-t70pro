#!/usr/bin/env python3
"""Decode the MtkSd MtkSlot REG_BINARY value from WOA-devices.txt."""
import re, struct, sys
from pathlib import Path
text = Path(sys.argv[1]).read_text(errors='replace')
src = Path(sys.argv[2]).read_text().splitlines() if len(sys.argv) > 2 else []
m = re.search(r'MtkSlot(?:\s+REG_BINARY\s+|:\s*)([0-9A-Fa-f]+)', text)
if not m:
    sys.exit('no MtkSlot value')
b = bytes.fromhex(m.group(1))
ver, count, writes, _ = struct.unpack_from('<IiII', b, 0)
print(f'version {ver} events {count} writes {writes}')
flags = ['HostReady', 'Settled', 'Faulted', 'ClockOpen', 'Removed', 'Removing']
slots = 32


def interval(word):
    return f'{word & 0x3fff} ms' if word & 0x4000 else f'{word & 0x3fff} us'


for i in range(max(0, count - slots), count):
    line, present, fl, status, value, ms = struct.unpack_from('<HBBIII', b, 16 + (i % slots) * 16)
    f = ','.join(n for k, n in enumerate(flags) if fl & (1 << k))
    code = src[line - 1].strip() if 0 < line <= len(src) else ''
    if value == 0x535800FD:
        code = 'Card may still be programming. Power cycle and card reset withheld.'
    print(f'#{i:3d} {ms:>9} ms line {line:5d} present {present} status {status:#010x} value {value:#010x} [{f}] {code[:90]}')
    # A card response can contain the same bits. Require a complete pair,
    # including when the two notes straddle the end of the physical ring.
    source = {0x5359: 'IRQ', 0x535a: 'poll'}.get(value >> 16)
    if ver == 1 and source and status & 0x80000000 and i + 1 < count:
        end = struct.unpack_from('<HBBIII', b, 16 + ((i + 1) % slots) * 16)
        elapsed = (end[5] - ms) & 0xffffffff
        if (end[:3] == (line, present, fl) and end[4] in (0x53540018, 0x53540019)
                and 1000 <= end[3] < 10000 and elapsed <= end[3] + 1):
            print(f'  CMD{end[4] & 0xff} first XFER_COMPL by {source} at {ms} ms since boot, '
                  f'{interval(status)} from DMA start, {interval(status >> 16)} to DPC observation, '
                  f'{interval(value)} from DPC observation through DMA STOP, '
                  f'~{elapsed} ms from first observation to slot completion')
