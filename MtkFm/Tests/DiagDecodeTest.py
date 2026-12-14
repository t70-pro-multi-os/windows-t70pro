#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""decode-fm-diag.py against a record laid out by the C structure (DiagSample
on stdin): every field at its Diagnostics.h offset, the report, the accepted
text forms, the offline-hive walk and the error cases."""
import importlib.util
import io
import json
import os
import struct
import subprocess
import sys
import tempfile
import types

decoder_path = sys.argv[1]
spec = importlib.util.spec_from_file_location('decode_fm_diag', decoder_path)
dec = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dec)

text = sys.stdin.read().strip()
data = bytes.fromhex(text)
assert len(data) == 0x100
r = dec.decode(data)
assert (r['Magic'], r['Version'], r['Size']) == (0x47444D46, 1, 0x100)
checked = 0
for name, fmt, offset in dec.FIELDS[3:]:
    want = 0xA0000000 + offset // 4
    if fmt == '<Q':
        want |= (want + 1) << 32
    assert r[name] == want, (name, hex(offset), hex(r[name]))
    checked += 1
assert r['Clock'] == [0xA0000000 + 0x70 // 4 + i for i in range(11)]
# Every 32-bit word is checked: header, named fields (the generation is two), clock.
assert checked + 3 + 1 + 11 == 0x100 // 4, checked

run = lambda args, stdin: subprocess.run([sys.executable, '-I', decoder_path, *args], input=stdin,
                                         capture_output=True, text=True)
out = run(['-', '--json'], text)
assert out.returncode == 0, out.stderr
assert json.loads(out.stdout) == dict(json.loads(json.dumps(r)), Values={})
out = run([text], '')
assert out.returncode == 0 and 'MtkFm diag v1: write 2684354563' in out.stdout, out.stdout + out.stderr

# A realistic record: OPEN never returned after a failed power-up that
# lacked the patch file.
real = bytearray(0x100)
def put(offset, value, fmt='<I'):
    struct.pack_into(fmt, real, offset, value)
for offset, value in ((0x00, 0x47444D46), (0x04, 1), (0x08, 0x100), (0x0C, 41), (0x10, 123456),
                      (0x14, 0x113), (0x18, 0x12), (0x1C, 0), (0x20, (0x6635 << 16) | (1 << 8) | 2),
                      (0x24, 3), (0x28, 0xC000000F), (0x2C, (7 << 24) | (0x07 << 16) | 9010),
                      (0x30, 1), (0x34, 2), (0x3C, 0x6789), (0x40, 0x6635), (0x44, 1996),
                      (0x50, 0), (0x54, 0), (0x60, 0x6635), (0x64, 0), (0x68, 0x1005), (0x6C, 0),
                      (0x9C, 0x80 | 0x100 | 0x200), (0xA0, 1), (0xA4, 1), (0xB0, 2), (0xB4, 1),
                      (0xB8, 1), (0xBC, 0xA01), (0xC0, 0xC00000B5), (0xC8, 150), (0xEC, 0x07), (0xF0, 7)):
    put(offset, value)
put(0x48, 6, '<Q')
for i in range(11):
    put(0x70 + 4 * i, 0x100 + i)
buf = io.StringIO()
dec.report(dec.decode(bytes(real)), buf, {'Attempt': 0x113, 'Stage': 0x12, 'Status': 0})
buf = buf.getvalue()
for expected in ('MtkFm diag v1: write 41, tick 123456 ms',
                 'stopped inside stage 0x13 Open (OPEN of the FM function)',
                 'last stage 0x12 Query (wait for CONN READY with FM): 0x00000000 SUCCESS; '
                 'A-die 0x6635, state READY, functions 0x2 (FM)',
                 'first failure: stage 0x3 Patch (patch download): 0xc000000f NO_SUCH_FILE; '
                 'core NoFirmware, last command Enable, 90.10 MHz',
                 'CONN: state READY, functions 0x2 (FM), chip 0x6789, A-die 0x6635, flags 0x0, generation 6, max write 1996',
                 'receiver 0x6635: ROM 0, patch v0 0 bytes', 'CONN hw id 0x1005', 'frequency: off',
                 'flags 0x380: target open, started (D0), app handle open',
                 '1 up, 1 failed, 0 down, 0 resets', '2 opens, 1 closes; last READY wait 150 ms',
                 'supplier: 1 failed requests, last OPEN 0xc00000b5 IO_TIMEOUT; 0 WRITE retries',
                 'last core failure NoFirmware', 'clock snapshot: 0x100 0x101',
                 'Attempt = 0x113 (0x13 Open', 'Status = 0x0 (0x00000000 SUCCESS)'):
    assert expected in buf, (expected, buf)
assert 'VCN28' not in buf
# A reset record and MT6631.
put(0x14, 0x114); put(0x18, 0x14); put(0x20, 3); put(0x24, 0x15); put(0x28, 0xC000020D); put(0x2C, 0xA04)
put(0x40, 0x6631); put(0x6C, 101700); put(0x9C, 0x1 | 0x8 | 0x20 | 0x40)
buf = io.StringIO()
dec.report(dec.decode(bytes(real)), buf)
buf = buf.getvalue()
for expected in ('last stage 0x14 Close (CLOSE of the session): 0x00000000 SUCCESS; session 3',
                 'first failure: stage 0x15 Reset (session lost to a CONN reset): 0xc000020d CONNECTION_RESET; after READ',
                 'MT6631 needs VCN28', 'frequency: 101.70 MHz',
                 'flags 0x69: powered, RDS, 75 us de-emphasis, session open'):
    assert expected in buf, (expected, buf)
assert 'stopped inside' not in buf

# Text forms: reg query output, a .reg export (also UTF-16), byte lists.
query = ('\r\nHKEY_LOCAL_MACHINE\\SYSTEM\\CurrentControlSet\\Enum\\MTK\\MT6789_FM\\0\\Device Parameters\\MtkFm\r\n'
         '    Attempt    REG_DWORD    0x113\r\n    Stage    REG_DWORD    0x12\r\n'
         '    Diag    REG_BINARY    ' + text.upper() + '\r\n\r\nEnd of search: 2 match(es) found.\r\n')
assert dec.parse_text(query) == data and dec._dword_values(query) == {'Attempt': 0x113, 'Stage': 0x12}
lines = ','.join(f'{b:02x}' for b in data)
reg = ('Windows Registry Editor Version 5.00\r\n\r\n'
       '[HKEY_LOCAL_MACHINE\\SYSTEM\\ControlSet001\\Enum\\MTK\\MT6789_FM\\0\\Device Parameters\\MtkFm]\r\n'
       '"Attempt"=dword:00000113\r\n"Diag"=hex:' + '\\\r\n  '.join(lines[i:i + 75] for i in range(0, len(lines), 75))
       + '\r\n"Status"=dword:c00000b5\r\n')
assert dec.parse_text(reg) == data and dec._dword_values(reg) == {'Attempt': 0x113, 'Status': 0xC00000B5}
with tempfile.TemporaryDirectory() as tmp:
    for name, encoded in (('export.reg', reg.encode('utf-16')), ('query.txt', query.encode())):
        path = os.path.join(tmp, name)
        with open(path, 'wb') as f:
            f.write(encoded)
        out = run([path, '--json'], '')
        assert out.returncode == 0, out.stdout + out.stderr
        decoded = json.loads(out.stdout)
        assert decoded['Writes'] == r['Writes'] and decoded['Values']['Attempt'] == 0x113, decoded['Values']
        out = run([path], '')
        assert out.returncode == 0 and 'Attempt = 0x113' in out.stdout, out.stdout
assert dec.parse_text('\n'.join(str(b) for b in data)) == data
assert dec.parse_text(' '.join(text[i:i + 8] for i in range(0, len(text), 8))) == data

# Errors.
for bad, message in ((b'\0' * 0x100, 'magic'), (data[:0xFF], 'unknown layout'), (data[:8], 'too short'),
                     (data[:4] + b'\2\0\0\0' + data[8:], 'unknown layout'), (data + b'\0', 'unknown layout')):
    try:
        dec.decode(bad)
    except ValueError as e:
        assert message in str(e), (message, e)
    else:
        raise AssertionError(message)
out = run(['-'], text[:-1])
assert out.returncode == 1 and 'error' in out.stdout
out = run(['-'], '00' * 0x100)
assert out.returncode == 1 and 'not FMDG' in out.stdout
out = run(['-'], 'nothing here')
assert out.returncode == 1 and 'no Diag hex' in out.stdout

# Offline SYSTEM hive: the Select\Current control set, any bus, the MtkFm
# subkey or Device Parameters itself, values as bytes or as hex, untrimmed.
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
tree = Key('', [
    Key('Select', values=[Value('Current', 2), Value('Default', 2)]),
    Key('ControlSet001', [Key('Enum', [Key('MTK', [Key('MT6789_FM', [Key('0', [Key('Device Parameters', [
        Key('MtkFm', values=[Value('Diag', b'\0' * 4)])])])])])])]),
    Key('ControlSet002', [Key('Enum', [
        Key('ACPI', [Key('MTKF0001', [Key('0', [Key('Device Parameters', values=[Value('Diag', data)])])])]),
        Key('MTK', [
            Key('MT6789_GNSS', [Key('0', [Key('Device Parameters', values=[Value('Diag', data)])])]),
            Key('MT6789_FM', [
                Key('0', [Key('Device Parameters', [Key('MtkFm', values=[
                    Value('Attempt', 0x113), Value('Stage', 0x12), Value('Diag', data), Value('Other', 5)])])]),
                Key('1', [Key('Device Parameters', values=[Value('Diag', text), Value('Status', 0)])]),
                Key('2', [Key('Device Parameters', [Key('MtkFm', values=[Value('Attempt', 0x110)])])]),
                Key('3')])])])])])
class Hive:
    def __init__(self, path):
        assert path == 'SYSTEM'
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
base = '\\ControlSet002\\Enum\\MTK\\MT6789_FM\\'
assert [(label, raw, values) for label, raw, values in found] == [
    (base + '0', data, {'Attempt': 0x113, 'Stage': 0x12}), (base + '1', data, {'Status': 0}),
    (base + '2', None, {'Attempt': 0x110}), (base + '3', None, {})], found
assert calls and not any(calls)
out = io.StringIO()
saved, sys.stdout = sys.stdout, out
try:
    status = dec.main(['--hive', 'SYSTEM'])
finally:
    sys.stdout = saved
out = out.getvalue()
assert status == 1 and out.count('MtkFm diag v1') == 2 and out.count('no Diag value') == 2, out
assert 'Attempt = 0x110' in out and 'Stage = 0x12 (0x12 Query' in out
print('decode-fm-diag: every field at its C offset, report, text forms, hive walk and errors passed')
