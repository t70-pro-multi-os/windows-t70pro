#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check SD timing pairs, rollover, legacy notes and v1 through v5 snapshots."""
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


def snapshot(data):
    return 'MtkSdIo REG_BINARY ' + data.hex() + '\n'


# v1 has no IRQ counters. Only v3 and later have the request breakdown.
for version, size in ((1, 72), (2, 80), (3, 200), (4, 232)):
    legacy = bytearray(io[:size])
    struct.pack_into('<5I', legacy, 0, version, 3, 1234, 1, 2)
    struct.pack_into('<2Q', legacy, 56 if version == 1 else 64, 7000, 18000)
    if version >= 3:
        struct.pack_into('<3I', legacy, 80, 47, 25, 1220)
    out = decode('decode-progress.py', snapshot(legacy))
    assert 'read 7.00 ms/command, write 9.00 ms/command' in out
    assert ('poll wakes' in out) == (version >= 2)
    assert ('longest SD request 47 ms' in out) == (version >= 3)
    assert ('writes taking at least 1 s: 127' in out) == (version >= 4)
    assert 'XFER_COMPL' not in out

# The v4 summary and both v5 details describe individual transfers.
v5 = io + bytearray(88)
struct.pack_into('<3I', v5, 0, 5, 3, 9000)
peak = (5100, 1911668, 504, 25, 1, 1911500, 191, 1900033, 11467, 84, 32)
recent = (8754, 1000000, 1, 24, 2, 999900, 0, 0, 999900, 0, 11)
struct.pack_into('<11I', v5, 232, *peak)
struct.pack_into('<11I', v5, 276, *recent)
out = decode('decode-progress.py', snapshot(v5))
assert 'writes taking at least 1 s: 127' in out and '1911.67 ms (504 blocks)' in out
assert 'peak write: CMD25, 504 blocks, 1911668 us total, completed at 5100 ms since boot' in out
assert 'first XFER_COMPL by IRQ +1911500 us, last pending +1900033 us (191 pending checks)' in out
assert 'max check gap 11467 us' in out and 'DPC service 84 us, service through DMA STOP 32 us' in out
assert 'latest slow write: CMD24, 1 block, 1000000 us total, completed at 8754 ms since boot' in out
assert 'first XFER_COMPL by poll +999900 us, last pending not observed (0 pending checks)' in out
assert 'max check gap 999900 us' in out and 'DPC service 0 us, service through DMA STOP 11 us' in out

# A pending check at DMA start is different from no pending check.
at_start = bytearray(v5)
struct.pack_into('<II', at_start, 276 + 24, 1, 0)
assert 'last pending +0 us (1 pending check)' in decode('decode-progress.py', snapshot(at_start))

# Omit only unavailable details. Matching completion times alone are insufficient.
missing = bytearray(v5)
struct.pack_into('<I', missing, 232 + 16, 0)
out = decode('decode-progress.py', snapshot(missing))
assert 'peak write:' not in out and 'latest slow write:' in out
struct.pack_into('<I', missing, 276 + 16, 0)
out = decode('decode-progress.py', snapshot(missing))
assert 'XFER_COMPL' not in out and 'writes taking at least 1 s: 127' in out
same = bytearray(v5)
struct.pack_into('<11I', same, 276, *peak)
out = decode('decode-progress.py', snapshot(same))
assert out.count('first XFER_COMPL') == 1 and 'peak and latest slow write:' in out
struct.pack_into('<I', same, 316, 33)
assert decode('decode-progress.py', snapshot(same)).count('first XFER_COMPL') == 2

# A truncated tail cannot fall back to v4 or replace the last valid delta baseline.
later = bytearray(v5)
struct.pack_into('<II', later, 4, 4, 12000)
cuts = (4, 232, 275, 276, 319)
out = decode('decode-progress.py', snapshot(v5) + ''.join(snapshot(later[:n]) for n in cuts) + snapshot(later))
for n in cuts:
    assert f'MtkSdIo version 5 truncated ({n} of 320 bytes)' in out
assert out.count('MtkSdIo saved snapshot') == 2 and out.count('first XFER_COMPL') == 4
assert out.count('since previous saved snapshot: 3.0 s') == 1
print('SD timing pairs, ring and boot clock wrap, v1-v5 snapshots and truncated v5 decode passed')
