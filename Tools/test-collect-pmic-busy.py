#!/usr/bin/env python3
"""Check that MtkBatteryPmicBusy gets from the collector to the decoder.

Usage: test-collect-pmic-busy.py [REPORT]

The collector is PowerShell and reads a live Windows registry, so it cannot run
on the build host. This test checks the collector's source for the
MtkBatteryPmicBusy branch, writes the lines that branch prints for a known
172-byte record, and feeds reports in the collector's format to
decode-pmic-busy.py. REPORT is a report taken on a device: its own lines are
kept and the record is added under the battery device.
"""
import os
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
COLLECTOR = os.path.join(HERE, 'T70-Collect-WoA-Full-Diagnostics.cmd')
DECODER = os.path.join(ROOT, 'Platforms', 'Teclast', 't70proPkg', 'Tools', 'decode-pmic-busy.py')
FMT = '<IHHI8I8I4BI4BI14I4BI4BI'
RAW = '  MtkBatteryPmicBusy: '
GOOD = '  PmicBusyTrace: header ok version=1 size=164 length='
TOTAL = ' busyTotal='
TAIL = '; boundary in raw hex (decode-pmic-busy.py), holder not recorded'
BADLEN = '  PmicBusyTrace: invalid length='
BADHEAD = '  PmicBusyTrace: invalid header magic=0x'
KEPT = '; raw hex kept, boundary unknown, holder unknown'
checks = 0


def check(condition, what):
    global checks
    checks += 1
    if not condition:
        raise SystemExit('FAILED: ' + what)


def record(source=3, phase=1, detail=0xC0EE0204, magic=0x59534250, tail=True):
    by_source = [0] * 8
    by_phase = [0] * 8
    by_source[source] += 2
    by_source[7] += 1
    by_phase[phase] += 2
    by_phase[0] += 1
    first = (source, phase, 0xFF, 0xFF, detail)
    last = (7, 0, 0xFF, 0xFF, (2 << 16) | 1)
    counters = (5, 2, 0xC0EE0204, 5, 0, 0, 0, 0, 0, 0, 9, 3, 0, 3)
    data = struct.pack(FMT, magic, 1, 164, 3, *by_source, *by_phase, *first, *last, *counters, *first, *last)
    return data + struct.pack('<II', 41000, 4) if tail else data


def collector_lines(blob):
    """The lines the collector's MtkBatteryPmicBusy branch prints for these bytes."""
    lines = [RAW + blob.hex().upper()]
    if len(blob) not in (172, 164):
        return lines + [BADLEN + '%d (expected 172 or 164)' % len(blob) + KEPT]
    magic, version, size, total = struct.unpack('<IHHI', blob[:12])
    if (magic, version, size) == (0x59534250, 1, 164):
        return lines + [GOOD + '%d' % len(blob) + TOTAL + '%d' % total + TAIL]
    return lines + [BADHEAD + '%08X version=%d size=%d length=%d' % (magic, version, size, len(blob)) + KEPT]


def report(lines):
    body = ['T70 Pro Windows full device diagnostic v4', 'ACPI\\HANA67AE\\0 [Device Parameters]',
            '  MtkBatteryDiag: 4D425444', '  BatterySnapshot: result=3 ok=0 failed=11 millisecondsSinceBoot=41000']
    body += lines + ['ACPI\\HANA67AF\\0 [Device Parameters]', '  MtkCameraHubDiag: <non-scalar omitted>',
                     '=== Busy attribution ===', 'End of report.']
    return (chr(13) + chr(10)).join(body + ['']).encode('utf-8-sig')


def run(data):
    with tempfile.NamedTemporaryFile(suffix='.txt', delete=False) as handle:
        handle.write(data)
    try:
        done = subprocess.run([sys.executable, DECODER, handle.name], capture_output=True, text=True)
    finally:
        os.unlink(handle.name)
    return done.returncode, done.stdout + done.stderr


def source_checks():
    raw = open(COLLECTOR, 'rb').read()
    check(chr(10).encode() not in raw.replace(b'\r\n', b''), 'collector keeps CRLF line ends')
    text = raw.decode('utf-8')
    for literal in (RAW, GOOD, TOTAL, TAIL, BADLEN, BADHEAD, KEPT):
        check("'" + literal in text, 'collector prints ' + literal.strip())
    for code in ("$field.Name -eq 'MtkBatteryPmicBusy' -and $field.Value -is [byte[]]",
                 "[BitConverter]::ToString($blob) -replace '-',''", '[BitConverter]::ToUInt32($blob,0)',
                 '-ne 0x59534250', '[BitConverter]::ToUInt16($blob,4)', '[BitConverter]::ToUInt16($blob,6)',
                 '-ne 172 -and $blob.Length -ne 164', '[BitConverter]::ToUInt32($blob,8)', 'holder unknown)'):
        check(code in text, 'collector has ' + code)
    check(text.count("'MtkBatteryPmicBusy'") == 1, 'one MtkBatteryPmicBusy branch')
    start = text.index("} elseif ($field.Name -eq 'MtkBatteryPmicBusy'")
    block = text[start:text.index("Line ('  ' + $field.Name", start)]
    code = ''.join(part for i, part in enumerate(block.split("'")) if i % 2 == 0)
    check(code.count('(') == code.count(')') and code.count('{') == code.count('}'),
          'brackets of the branch balance')
    check("(Value $field.Value)" in text and "return '<non-scalar omitted>'" in text,
          'other values still go through Value')


def main():
    source_checks()
    good = record()
    code, out = run(report(collector_lines(good)))
    check(code == 0, 'decoder accepts a collector report: ' + out)
    for want in ('ACPI\\HANA67AE\\0 [Device Parameters]: MtkBatteryPmicBusy', 'written 41000 ms after boot',
                 'first boundary: source=Prm(3) phase=Lock(1) ntstatus=0xC0EE0204 PRM module already locked',
                 'first holder:   unknown (PRM refused', 'last  boundary: source=Register(7)',
                 'OTP busy bit set', 'last  holder:   unknown (a PMIC register'):
        check(want in out, 'decoder prints ' + want + ': ' + out)
    code, out = run(report(collector_lines(record(source=2, phase=4, detail=0x20))))
    check(code == 0 and 'first holder:   this driver image' in out, 'local boundary names this image: ' + out)
    code, out = run(report([RAW + '<non-scalar omitted>']))
    check(code == 1 and 'not captured' in out and 'holder:   unknown' in out, 'old collector output: ' + out)
    for bad in (record(magic=0x12345678), good[:100]):
        lines = collector_lines(bad)
        check('invalid' in lines[1] and lines[1].endswith(KEPT), 'collector line for bad bytes')
        code, out = run(report(lines))
        check(code == 1 and 'boundary: unknown' in out and 'holder:   unknown' in out,
              'bad bytes stay unknown: ' + out)
    code, out = run(report([]))
    check(code == 1 and 'no MtkBatteryPmicBusy line' in out, 'report without the value: ' + out)
    code, out = run(good.hex().encode())
    check(code == 0 and 'first boundary: source=Prm(3)' in out, 'bare hex still decodes: ' + out)
    code, out = run(record(tail=False).hex().encode())
    check(code == 0 and 'written' not in out, '164-byte trace decodes: ' + out)
    if len(sys.argv) > 1:
        device_report(sys.argv[1], good)
    print('collector to decoder: %d checks passed' % checks)


def device_report(path, good):
    raw = open(path, 'rb').read()
    code, out = run(raw)
    if RAW.strip().encode() in raw:
        print('device report already holds the value, decoder exit %d:' % code)
        print(out)
        return
    check(code == 1 and 'no MtkBatteryPmicBusy line' in out, 'device report as collected: ' + out)
    lines = raw.split(b'\r\n')
    at = [i for i, line in enumerate(lines) if line.startswith(b'  MtkBatteryDiag: ')]
    check(len(at) == 1, 'device report has one MtkBatteryDiag line')
    at = at[0] + (2 if lines[at[0] + 1].startswith(b'  BatterySnapshot: ') else 1)
    head = [line for line in lines[:at] if line[:1] not in (b' ', b'\t', b'')][-1].decode()
    lines[at:at] = [line.encode() for line in collector_lines(good)]
    code, out = run(b'\r\n'.join(lines))
    check(code == 0 and head + ': MtkBatteryPmicBusy' in out and 'first boundary: source=Prm(3)' in out,
          'record under the battery device of a device report: ' + out)
    print('device report %s: record added under %s and decoded' % (os.path.basename(path), head))


if __name__ == '__main__':
    main()
