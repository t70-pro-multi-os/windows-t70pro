#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the SD timing pair, rollover, legacy notes and the v4 reader."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

readers = Path(__file__).resolve().parents[1] / 'Tools' / 'records'


def decode(reader, text):
    with tempfile.TemporaryDirectory(prefix='sd-record-') as temp:
        path = Path(temp) / 'records.txt'
        path.write_text(text)
        return subprocess.check_output([sys.executable, readers / reader, path], text=True)


def note(index, status, value, ms, line=123):
    struct.pack_into('<HBBIII', slot, 16 + (index % 32) * 16,
                     line, 1, 11, status, value, ms & 0xffffffff)


slot = bytearray(528)
struct.pack_into('<4I', slot, 0, 1, 37, 18, 74)
note(30, 0, 0x535800fd, 0xffffffef)
# A real pair can cross both the ring boundary and the boot clock rollover.
note(31, 0x80000030 | ((0x4000 | 1050) << 16), 0x53590000 | 3077, 0xfffffff0)
note(32, 1053, 0x53540019, 0xfffffff0 + 1053)
note(33, 0x80004000 | 1061, 0x535a0000, 2100)
note(34, 1061, 0x53540018, 2100)
# A matching tag on a different line and a missing successor are not pairs.
note(35, 0x80000000, 0x53590000, 2110, line=50)
note(36, 1100, 0x53540019, 3210)
text = 'MtkSlot REG_BINARY ' + slot.hex() + '\n'
out = decode('decode-woaslot.py', text)
assert 'Power cycle and card reset withheld' in out
assert out.count('first XFER_COMPL') == 2
assert 'CMD25 first XFER_COMPL by IRQ' in out and '48 us from DMA start' in out
assert '1050 ms to DPC observation' in out and '3077 us from DPC observation' in out
assert '~1053 ms from first observation to slot completion' in out
assert 'CMD24 first XFER_COMPL by poll' in out and '1061 ms from DMA start' in out
assert decode('decode-woaslot.py', 'MtkSlot: ' + slot.hex()) == out

io = bytearray(232)
struct.pack_into('<I', io, 0, 4)
struct.pack_into('<8I', io, 200, 127, 1911668, 504, 28, 1911616, 0, 0, 4)
out = decode('decode-progress.py', text + 'MtkSdIo REG_BINARY ' + io.hex())
assert 'MtkSlot v1 events 37' in out and 'writes taking at least 1 s: 127' in out
assert '1911.67 ms (504 blocks)' in out and 'data transfer 1911.62 ms' in out
# No successor in the logical record, even if stale bytes look plausible.
slot = bytearray(528)
struct.pack_into('<4I', slot, 0, 1, 1, 1, 0)
note(0, 0x80004000 | 1061, 0x535a0000, 2100)
note(1, 1061, 0x53540018, 2100)
assert 'first XFER_COMPL' not in decode('decode-woaslot.py', 'MtkSlot REG_BINARY ' + slot.hex())
print('SD timing pairs, ring and boot clock wrap, legacy slot notes and v4 decode passed')
