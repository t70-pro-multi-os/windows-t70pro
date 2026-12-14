#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""decode-audio-diag.py against a record written by the C structure
(RenderDiagTest --sample on stdin): every field at its documented offset,
version 1 records, the FM section of version 2, the accepted text forms,
the offline-hive walk and the error cases."""
import importlib.util
import io
import json
import struct
import subprocess
import sys
import types

decoder_path = sys.argv[1]
spec = importlib.util.spec_from_file_location('decode_audio_diag', decoder_path)
dec = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dec)

text = sys.stdin.read().strip()
data = bytes.fromhex(text)
assert len(data) == 0x588
r = dec.decode(data)

# Header and counters: RenderDiagTest puts 0xa0000000 + word index into every
# 32-bit word before the amplifier results, then a valid magic/version/size.
assert (r['Magic'], r['Version'], r['Size']) == (0x4744524D, 2, 0x588)
words = (['Magic', 'Version', 'Size', 'Sequence', 'Reason', 'Flags', 'MsSinceRun', 'MsSinceBoot']
         + dec.COUNTERS + dec.STREAM
         + ['ErrorWhere', 'ErrorStatus', 'ErrorLocation', 'ErrorValue', 'PlatformStatus', 'PlatformCode',
            'PlatformLocation', 'PlatformValue', 'AfeResetWrites', 'AfeResetStatus', 'AmpProfileState'])
assert len(words) == 0xE0 // 4
for i, name in enumerate(words[3:], 3):
    assert r[name] == 0xA0000000 + i, (name, hex(r[name]))
for c, a in enumerate(r['Amp']):
    assert a == {'ChipId': 0x2113, 'ResetCode': 6 - c, 'ResetValue': 0x55AA, 'ProfileCode': c,
                 'ProfileWritten': 0x30 + c, 'ProfileSkipped': 0x40 + c, 'PowerCode': 4 + c,
                 'PowerRegister': 1, 'PowerValue': 0x0311 + c, 'PowerUps': 7 + c,
                 'PowerStatus': 0xC00000B5 + c}, a
for k, label in enumerate(('AfeFound', 'AfeRun', 'AfeLatest')):
    s = r[label]
    assert (s['Status'], s['Ms'], s['Valid'], s['LaterCur'], s['LaterUs']) == (
        0xC0000000 + k, 1000 * k, 0xFFFFFFFF >> k, 0x1234000 + k, 2000 if k else 0), (label, s)
    assert s['Value'] == [((k + 1) * 0x11000000) | i for i in range(32)]
for k, label in enumerate(('AmpFound', 'AmpRun', 'AmpLatest')):
    for c, s in enumerate(r[label]):
        assert (s['Status'], s['Ms'], s['Valid'], s['Reset']) == (
            0x100 * k + c, 500 * k + c, 0xFFFF >> (k + c), 0 if k else 0x230 + c), (label, c, s)
        assert s['Value'] == [((k * 2 + c + 1) << 12) | i for i in range(16)]
assert r['Buffer'] == {'Peak': 32768, 'NonZero': 1234, 'Bytes': 7680, 'Ms': 2000}
assert (r['StartMsSinceBoot'], r['StartsSinceLoad']) == (5000, 2)
assert (r['StreamReleases'], r['ReleaseState']) == (3, 3 | 1 << 8)
assert [o for o, _ in dec.AFE] == [0x000, 0x004, 0x008, 0x00C, 0x010, 0x020, 0x024, 0x040, 0x048, 0x04C,
                                   0x050, 0x054, 0x058, 0x05C, 0x060, 0x064, 0x27C, 0x2E4, 0x2EC, 0x300,
                                   0x310, 0x3A0, 0x3A4, 0x3B4, 0x3D0, 0x3D4, 0x3F4, 0x8CC, 0x900, 0x904,
                                   0xDD0, 0x1B00]
assert [o for o, _ in dec.AMP] == [0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x13, 0x14,
                                   0x20, 0x21, 0x22, 0x26, 0x28]
# FM section (0x418): 0xb0000000 + word index; its snapshots after it.
assert len(dec.FM) == 16 and r['Fm'] == {k: 0xB0000000 + i for i, k in enumerate(dec.FM)}
for k, label in enumerate(('FmRun', 'FmLatest')):
    s = r[label]
    assert (s['Status'], s['Ms'], s['Valid'], s['LaterCur'], s['LaterUs']) == (
        0xC0000010 + k, 3000 * k + 7, 0xFFFFFFF0 >> k, 0x40000000 + k, 2000 if k else 0), (label, s)
    assert s['Value'] == [((k + 5) * 0x11000000) | i for i in range(32)]
assert [o for o, _ in dec.FM_AFE] == [0x000, 0x004, 0x010, 0x20C, 0x210, 0x214, 0x218, 0x21C, 0x220, 0x224,
                                      0x2E8, 0x3A0, 0x3A4, 0x3B4, 0x3D4, 0x60C, 0x980, 0x984, 0xC78, 0xC7C,
                                      0xC80, 0xC84, 0xC88, 0xC8C, 0xC90, 0xC94, 0xC98, 0xC9C, 0xCA0, 0xCA4,
                                      0xCA8, 0x1B00]
assert dec.FM_AFE[7][1] == 'AFE_VUL2_CUR' and dec.FM_AFE[25][1] == 'AFE_ASRC_2CH_CON5'
# Version 1: the same fields without the FM section.
v1 = bytearray(data[:0x418])
struct.pack_into('<II', v1, 4, 1, 0x418)
r1 = dec.decode(bytes(v1))
assert r1['Version'] == 1 and 'Fm' not in r1 and 'FmRun' not in r1
assert {k: v for k, v in r.items() if k not in ('Version', 'Size', 'Fm', 'FmRun', 'FmLatest')} == \
    {k: v for k, v in r1.items() if k not in ('Version', 'Size')}
v1_report = io.StringIO()
dec.report(r1, v1_report)
assert 'MtkRenderDiag v1' in v1_report.getvalue() and 'FM' not in v1_report.getvalue()

# Command line: JSON equals decode(); the text report handles any values.
run = lambda args, stdin: subprocess.run([sys.executable, decoder_path, *args], input=stdin,
                                         capture_output=True, text=True)
out = run(['-', '--json'], text)
assert out.returncode == 0, out.stderr
assert json.loads(out.stdout) == json.loads(json.dumps(r))
out = run([text], '')
assert out.returncode == 0 and 'MtkRenderDiag v2: record 2684354563' in out.stdout, out.stdout + out.stderr
assert 'FmRun: 0xc0000010 at 7 ms' in out.stdout and 'VUL2_CUR 0x40000001 2000 us later' in out.stdout, out.stdout

# A realistic record reads as plain statements.
real = bytearray(0x418)
def put(offset, value, fmt='<I'):
    import struct
    struct.pack_into(fmt, real, offset, value)
for offset, value in ((0, 0x4744524D), (4, 1), (8, 0x418), (0x0C, 3), (0x10, 3), (0x14, 0x1C7),
                      (0x18, 2000), (0x1C, 9000), (0x20, 1), (0x38, 1), (0x40, 1), (0x44, 200),
                      (0x48, 200), (0x50, 200), (0x80, 48000), (0x84, 2), (0x88, 16), (0xA8, 3),
                      (0xAC, 0x302), (0xB4, 0x109), (0xB8, 0xC00000B5), (0xBC, 1)):
    put(offset, value)
afe = [0] * 32
afe[0], afe[4], afe[7], afe[31], afe[5], afe[6] = 0x4, 1, 0x1001, 0x10, 1 << 5, 1 << 6
afe[11], afe[13], afe[15] = 0x40000000, 0x40000100, 0x40001DFF
for i, v in enumerate(afe):
    put(0x110 + 24 + 4 * i, v)
put(0x110 + 8, 0xFFFFFFFF)
put(0x110 + 4, 0xFFFFFFFF)
amp = [0x2113, 0x0311, 0, 0, 0x0003, 0x0000] + [0] * 10
for c in range(2):
    base = 0x2D8 + 48 * c
    put(base + 4, 0xFFFFFFFF)
    put(base + 8, 0xFFFF)
    put(base + 12, 0x0230)
    for i, v in enumerate(amp):
        put(base + 16 + 2 * i, v, '<H')
report = io.StringIO()
dec.report(dec.decode(bytes(real)), report)
report = report.getvalue()
for expected in ('record 3 (Timer), 2000 ms since RUN', 'running', 'I2S3 path found on at start',
                 'amplifier state retained', 'last error: stage 9 AmpPower: 0xc00000b5 IO_TIMEOUT',
                 'AFE clock gated', 'I2S3 EN 1, HD 1', 'mixer DL1->I2S3 CH1 1 CH2 1', '(cur inside ring)',
                 'PWDN 1, AMPPD 1, HMUTE 0', 'volume attenuation 0 dB', 'reset changed 0x0230',
                 'AfeRun: not taken', 'SYSST 0x0311 [PLLS(locked), CLKS(clock stable), SWS(switching), BSTS(boost done)]',
                 'streams released after their pin closed: 0\n'):
    assert expected in report, (expected, report)

# A release record: reason 7, the count, the state the pin left the stream
# in and failed attempts; a failed release names that state in the error.
put(0x10, 7)
put(0x410, 4)
put(0x414, 3 | 2 << 8)
put(0xB4, 0x400)
put(0xB8, 0xC00000B5)
put(0xBC, 3)
report = io.StringIO()
dec.report(dec.decode(bytes(real)), report)
report = report.getvalue()
for expected in ('record 3 (Release)', 'streams released after their pin closed: 4 (last left in RUN, 2 failed attempt(s))',
                 'last error: stream release (pin closed in RUN): 0xc00000b5 IO_TIMEOUT'):
    assert expected in report, (expected, report)

# A realistic FM record (version 2): the speaker idle, the FM capture
# running for 4 s with the clock gate it cleared, a refused notification,
# and an earlier failed start; latest from its timer.
fm = bytearray(0x588)
fm[:0x418] = real
struct.pack_into('<III', fm, 4, 2, 0x588, 21)
struct.pack_into('<I', fm, 0x10, 9)
struct.pack_into('<16I', fm, 0x418, 0x2F, 0, 4000, 2, 1, 1, 0, 200, 37, 5760, 192000, 1920,
                 0x34, 0xC000009C, 0xC94, 0xFF5987)
v = [0] * 32
v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9] = 0x4, 1, 10 << 24, 0, 0x40000000, 0, 0x40001680, 0, 0x4002EDFF
v[10], v[11], v[13], v[15], v[16], v[17] = 10 << 24, 0x4001, 0x4001, 480, 4, 8
v[18], v[20], v[25], v[31] = 0xA0D, 0x11, 0xFF5987, 0x80010
for o in (0x458, 0x4F0):
    struct.pack_into('<6I', fm, o, 0, 0 if o == 0x458 else 4000, 0xFFFFFFFF, 0x40001700 if o == 0x4F0 else 0,
                     2000 if o == 0x4F0 else 0, 0)
    struct.pack_into('<32I', fm, o + 24, *v)
report = io.StringIO()
dec.report(dec.decode(bytes(fm)), report)
report = report.getvalue()
for expected in ('record 21 (FmTimer)', 'FM: opened, published, running, ASRC clock gate cleared by FM (restored at stop), '
                 'notification refused (IRQ14 off)\n',
                 'FM open 0x00000000 SUCCESS; RUN reached 2, stopped 1, start failures 1, stop failures 0; 4000 ms since its RUN',
                 'FM IRQ14 200; GetPosition 37 (last 5760); ring 192000 B, period 1920 B',
                 'FM last error: stage 0x34 Connsys: 0xc000009c DEVICE_DATA_ERROR, location 0xc94, value 0xff5987',
                 'FmRun: 0x00000000 SUCCESS at 0 ms', 'FmLatest: 0x00000000 SUCCESS at 4000 ms, valid 0xffffffff, '
                 'VUL2_CUR 0x40001700 2000 us later',
                 'ASRC clock on (TOP_CON1 bit 12); AFE_ON 1; VUL2_ON 1; VUL2 mode 10, mono 0, HD 0',
                 'VUL2 base 0:40000000 cur 0:40001680 end 0:4002edff (cur inside ring)',
                 'IRQ14 on 1, AP 1, SCP 0, status 0, mode 10, count 480',
                 'CONNSYS I2S EN 1, mode 10, ASRC bypass 0; ASRC ASM_ON 1, CALI_EN 1; UL3 <- CONNSYS I2S CH1 1 CH2 1',
                 'AFE_VUL2_CUR=0x40001680', 'AFE_ASRC_2CH_CON5=0xff5987'):
    assert expected in report, (expected, report)
# Not opened (a version 2 record written before the FM open).
struct.pack_into('<16I', fm, 0x418, *([0, 0, 0xFFFFFFFF] + [0] * 13))
fm[0x458:0x588] = bytes(0x588 - 0x458)
report = io.StringIO()
dec.report(dec.decode(bytes(fm)), report)
for expected in ('FM: not opened\n', 'FM last error: none', 'FmRun: not taken', 'FmLatest: not taken', '- since its RUN'):
    assert expected in report.getvalue(), (expected, report.getvalue())

# Text forms: reg query output, a .reg export, PowerShell's byte list.
query = ('\r\nHKEY_LOCAL_MACHINE\\SYSTEM\\CurrentControlSet\\Enum\\ACPI\\HANA67AD\\0\\Device Parameters\r\n'
         '    MtkRenderDiag    REG_BINARY    ' + text.upper() + '\r\n\r\nEnd of search: 1 match(es) found.\r\n')
assert dec.parse_text(query) == data
lines = ','.join(f'{b:02x}' for b in data)
reg = ('Windows Registry Editor Version 5.00\r\n\r\n[HKEY_LOCAL_MACHINE\\SYSTEM\\ControlSet001\\Enum\\ACPI\\HANA67AD\\0\\Device Parameters]\r\n'
       '"MtkRenderDiag"=hex:' + ',\\\r\n  '.join(lines[i:i + 75] for i in range(0, len(lines), 75))
       + '\r\n"MtkStartStage"=dword:0000000a\r\n')
assert dec.parse_text(reg) == data
import tempfile, os
with tempfile.TemporaryDirectory() as tmp:
    for name, encoded in (('export.reg', reg.encode('utf-16')), ('query.txt', query.encode())):
        path = os.path.join(tmp, name)
        with open(path, 'wb') as f:
            f.write(encoded)
        out = run([path, '--json'], '')
        assert out.returncode == 0 and json.loads(out.stdout)['Sequence'] == r['Sequence'], out.stderr
assert dec.parse_text('\n'.join(str(b) for b in data)) == data
assert dec.parse_text(' '.join(text[i:i + 8] for i in range(0, len(text), 8))) == data

# Errors: magic, size, truncation, odd hex.
wrong_size = bytearray(data)
struct.pack_into('<I', wrong_size, 8, 0x418)             # version 2 with the version 1 size
v1_long = bytearray(v1) + bytes(0x170)
struct.pack_into('<I', v1_long, 8, 0x588)                # version 1 with the version 2 size
v3 = bytearray(data)
struct.pack_into('<I', v3, 4, 3)
for bad, message in ((b'\0' * 0x588, 'magic'), (data[:0x587], 'unknown layout'), (data[:16], 'too short'),
                     (data[:8] + b'\0\0\0\0' + data[12:], 'unknown layout'), (bytes(wrong_size), 'unknown layout'),
                     (bytes(v1_long), 'unknown layout'), (bytes(v3), 'unknown layout'),
                     (bytes(v1[:0x417]), 'unknown layout')):
    try:
        dec.decode(bad)
    except ValueError as e:
        assert message in str(e), (message, e)
    else:
        raise AssertionError(message)
out = run(['-'], text[:-1])
assert out.returncode != 0
out = run(['-'], '00' * 0x588)
assert out.returncode == 1 and 'not MRDG' in out.stdout

# Legacy offline SYSTEM hive: every control set and instance, values as bytes or as
# hex (regipy's two forms), untrimmed; other Device Parameters values listed.
calls = []
class Value:
    def __init__(self, name, value):
        self.name, self.value = name, value
class Key:
    def __init__(self, name, subkeys=(), values=()):
        self.name, self.subkeys, self.values = name, list(subkeys), list(values)
    def iter_subkeys(self):
        return iter(self.subkeys)
    def iter_values(self, trim_values=True):
        calls.append(trim_values)
        return iter(self.values)
params = lambda value, extra: Key('Device Parameters', values=[Value('MtkStartAttempt', 0)] + extra +
                                  ([Value('MtkRenderDiag', value)] if value is not None else []))
tree = Key('', [
    Key('ControlSet001', [Key('Enum', [Key('ACPI', [Key('HANA6793', [
        Key('0', [params(data, [Value('MtkStartStage', 9)])]),
        Key('1', [params(text, [])])])])])]),
    Key('ControlSet002', [Key('Enum', [Key('ACPI', [Key('HANA6793', [Key('0', [params(None, [])])])])])]),
    Key('Select'), Key('Setup')])
class Hive:
    def __init__(self, path):
        assert path == 'SYSTEM'
        self.root = tree
    def get_key(self, path):
        key = tree
        for part in path.strip('\\').split('\\'):
            key = next((k for k in key.subkeys if k.name == part), None)
            if key is None:
                raise KeyError(path)
        return key
sys.modules['regipy'] = types.ModuleType('regipy')
sys.modules['regipy.registry'] = types.SimpleNamespace(RegistryHive=Hive)
found = dec.from_hive('SYSTEM')
assert [(label, raw) for label, raw, _ in found] == [
    ('\\ControlSet001\\Enum\\ACPI\\HANA6793\\0', data), ('\\ControlSet001\\Enum\\ACPI\\HANA6793\\1', data),
    ('\\ControlSet002\\Enum\\ACPI\\HANA6793\\0', None)]
assert found[0][2] == {'MtkStartAttempt': 0, 'MtkStartStage': 9} and calls == [False, False, False]
out = io.StringIO()
saved, sys.stdout = sys.stdout, out
try:
    status = dec.main(['--hive', 'SYSTEM'])
finally:
    sys.stdout = saved
assert status == 1 and out.getvalue().count('MtkRenderDiag v2') == 2 and 'no MtkRenderDiag value' in out.getvalue()
assert 'MtkStartStage = 0x9' in out.getvalue()
print('decode-audio-diag: every record field at its C offset (versions 1 and 2, FM section), report, text forms, '
      'hive walk and errors passed')
