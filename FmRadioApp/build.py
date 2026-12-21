#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build and test the Windows ARM64 FM radio app (FmRadio.exe).

Runs the portable logic tests natively with address and undefined-behaviour
checks, runs the same tests as an ARM64 Windows image under emulation
(Windows/test-request.py), then builds FmRadio.exe without a C runtime and
checks its PE headers, imports and resources. Never touches a device.
"""
import argparse
import contextlib
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import zlib

R = Path(__file__).resolve().parents[2]
W = R / 'Windows'
T = W / 'Toolchain'
P = Path(__file__).resolve().parent

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--locked', action='store_true', help=argparse.SUPPRESS)
parser.add_argument('--test-only', action='store_true', help='run the host and ARM64 logic tests only')
parser.add_argument('--output-dir', type=Path, help='new artifact directory instead of Windows/Build/FmRadioApp')
args = parser.parse_args()
if args.output_dir:
    args.output_dir = args.output_dir.resolve()
    if args.output_dir.exists():
        parser.error('output directory must not already exist')
if not args.locked:
    lock = R / 'Resources/Scripts/with-build-lock'
    argv = [str(lock), 'MT6789', 'Build and test the Windows ARM64 FM radio app', '--', sys.executable,
            str(Path(__file__).resolve()), '--locked']
    if args.test_only:
        argv.append('--test-only')
    if args.output_dir:
        argv += ['--output-dir', str(args.output_dir)]
    os.execv(lock, argv)

os.chdir(R)
B = args.output_dir or W / 'Build/FmRadioApp'
B.mkdir(parents=True, exist_ok=args.output_dir is None)
Darwin = sys.platform == 'darwin'
Zig = os.environ.get('MTK_WINDOWS_ZIG')
Linker = [Zig, 'lld-link'] if Zig else ['lld-link']
sdk = T / 'microsoft.windows.sdk.cpp/c'
sdk_lib = T / 'microsoft.windows.sdk.cpp.arm64/c/um/arm64'
crt = next((T / 'msvc-crt-headers').rglob('excpt.h')).parent
includes = [sdk / 'Include/10.0.26100.0/shared', sdk / 'Include/10.0.26100.0/um',
            sdk / 'Include/10.0.26100.0/ucrt', crt]
commands = []

LOGIC = ['FmLogic.c', 'FmCore.c']
APP = ['FmGuids.c', 'FmDevice.c', 'FmAudio.c', 'FmApp.c', 'FmInstall.c']
TESTS = ['FmFake.c', 'FmTest.c']
LIBS = ['kernel32.Lib', 'User32.Lib', 'Gdi32.Lib', 'Ole32.Lib', 'shell32.lib', 'AdvAPI32.Lib', 'ComCtl32.Lib',
        'cfgmgr32.lib', 'avrt.lib', 'BufferOverflowU.lib']
ALLOWED_DLLS = {'kernel32.dll', 'user32.dll', 'gdi32.dll', 'ole32.dll', 'shell32.dll', 'advapi32.dll',
                'comctl32.dll', 'cfgmgr32.dll', 'avrt.dll'}
MIN_CHECKS = 400


def run(argv, cwd=None):
    argv = [str(x) for x in argv]
    commands.append(argv)
    p = subprocess.run(argv, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, cwd=cwd)
    if p.returncode:
        print(p.stdout)
        raise SystemExit(p.returncode)
    if p.stdout:
        print(p.stdout[-3000:], flush=True)
    return p.stdout


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def python_with_unicorn():
    for c in (os.environ.get('MTK_WINDOWS_PYTHON'), R.parent / '.venv/bin/python', sys.executable):
        if c and Path(c).exists() and subprocess.run([str(c), '-c', 'import unicorn'],
                                                     capture_output=True).returncode == 0:
            return str(c)
    raise SystemExit('No Python with unicorn for Windows/test-request.py: set MTK_WINDOWS_PYTHON')


@contextlib.contextmanager
def workdir():
    folder = Path(tempfile.mkdtemp(prefix='fm-radio-', dir=B))
    try:
        yield folder
    finally:
        for attempt in range(8):
            try:
                shutil.rmtree(folder)
                break
            except FileNotFoundError:
                break
            except OSError as e:
                if e.errno not in (39, 66) or attempt == 7:
                    raise
                time.sleep(.5)


# ---- the app icon, drawn here so no binary lives in the tree ----

def icon_pixels(size):
    """RGBA rows of a radio on a rounded blue square, 4x4 supersampled."""
    blue, white = (37, 99, 235), (255, 255, 255)

    def rounded(x, y, x0, y0, x1, y1, r):
        if not (x0 <= x <= x1 and y0 <= y <= y1):
            return False
        cx = min(max(x, x0 + r), x1 - r)
        cy = min(max(y, y0 + r), y1 - r)
        return (x - cx) ** 2 + (y - cy) ** 2 <= r * r

    def segment(x, y, ax, ay, bx, by, w):
        dx, dy = bx - ax, by - ay
        t = max(0.0, min(1.0, ((x - ax) * dx + (y - ay) * dy) / (dx * dx + dy * dy)))
        return (x - ax - t * dx) ** 2 + (y - ay - t * dy) ** 2 <= (w / 2) ** 2

    def color(x, y):
        if not rounded(x, y, .04, .04, .96, .96, .2):
            return None
        c = blue
        if segment(x, y, .30, .40, .72, .14, .06) or rounded(x, y, .14, .38, .86, .84, .1):
            c = white
        if rounded(x, y, .14, .38, .86, .84, .1):
            if any(.22 <= x <= .48 and g <= y <= g + .05 for g in (.49, .59, .69)):
                c = blue
            if (x - .67) ** 2 + (y - .61) ** 2 <= .12 ** 2:
                c = white if (x - .67) ** 2 + (y - .61) ** 2 <= .04 ** 2 else blue
        return c

    rows, n = [], 4
    for py in range(size):
        row = []
        for px in range(size):
            acc, hits = [0, 0, 0], 0
            for sy in range(n):
                for sx in range(n):
                    c = color((px + (sx + .5) / n) / size, (py + (sy + .5) / n) / size)
                    if c:
                        hits += 1
                        acc = [a + b for a, b in zip(acc, c)]
            row.append((tuple(a // hits for a in acc) if hits else (0, 0, 0)) + (255 * hits // (n * n),))
        rows.append(row)
    return rows


def icon_bmp(size):
    rows = icon_pixels(size)
    header = struct.pack('<IiiHHIIiiII', 40, size, size * 2, 1, 32, 0, 0, 0, 0, 0, 0)
    pixels = b''.join(bytes((b, g, r, a)) for row in reversed(rows) for (r, g, b, a) in row)
    mask = bytes(((size + 31) // 32) * 4 * size)
    return header + pixels + mask


def icon_png(size):
    rows = icon_pixels(size)
    raw = b''.join(b'\0' + b''.join(bytes(p) for p in row) for row in rows)

    def chunk(kind, data):
        return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data) & 0xffffffff)
    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', size, size, 8, 6, 0, 0, 0)) +
            chunk(b'IDAT', zlib.compress(raw, 9)) + chunk(b'IEND', b''))


def write_icon(path):
    images = [(s, icon_bmp(s)) for s in (16, 20, 24, 32, 40, 48, 64)] + [(256, icon_png(256))]
    out = struct.pack('<HHH', 0, 1, len(images))
    offset = 6 + 16 * len(images)
    for s, data in images:
        out += struct.pack('<BBBBHHII', s % 256, s % 256, 0, 0, 1, 32, len(data), offset)
        offset += len(data)
    path.write_bytes(out + b''.join(d for _, d in images))


# ---- checks on the sources ----

def check_strings():
    rc = (P / 'FmRadio.rc').read_text(encoding='utf-8')
    defined = dict(re.findall(r'#define (IDS_\w+) (\d+)', (P / 'resource.h').read_text()))
    table = re.search(r'^STRINGTABLE\nBEGIN\n(.*?)^END$', rc, re.S | re.M).group(1)
    ids = set()
    for key in re.findall(r'^\s+(\w+) "', table, re.M):
        ids.add(int(defined[key]) if key in defined else int(key))
    missing = [k for k, v in defined.items() if int(v) not in ids and k != 'IDS_CORE_BASE']
    assert not missing, ('strings without text', missing)
    core = (P / 'FmCore.h').read_text()
    messages = re.search(r'FM_MSG_NONE = 0,(.*?)FM_MSG_CORE_COUNT', core, re.S).group(1)
    count = len(re.findall(r'FM_MSG_\w+', messages))
    absent = [1000 + i for i in range(1, count + 1) if 1000 + i not in ids]
    assert not absent, ('controller messages without text', absent)
    used = set(re.findall(r'\bIDS_\w+', ''.join((P / f).read_text() for f in APP)))
    undefined = sorted(used - set(defined))
    assert not undefined, ('string ids used but not defined', undefined)
    return len(ids)


with workdir() as d:
    string_count = check_strings()

    # 1. Host tests with address and undefined-behaviour checks.
    host = d / 'fmtest-host'
    cc = 'clang' if Darwin else 'gcc'
    run([cc, '-std=c11', '-g', '-O1', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-DFM_PORTABLE',
         '-DFM_TEST_HOST', '-I', P, '-I', W / 'MtkFm', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
         '-fno-builtin', *[P / f for f in LOGIC + TESTS], '-o', host])
    host_output = run([host])
    host_checks = int(re.search(r'(\d+) checks, passed', host_output).group(1))
    assert host_checks >= MIN_CHECKS

    # 2. The same tests as an ARM64 Windows image, run by Windows/test-request.py.
    overlay = d / 'includes.json'
    overlay.write_text(json.dumps({'version': 0, 'case-sensitive': False, 'roots': [
        {'type': 'directory', 'name': str(folder), 'contents': [
            {'type': 'file', 'name': str(p.relative_to(folder)), 'external-contents': str(p)}
            for p in folder.rglob('*') if p.is_file()]} for folder in includes]}))
    flags = ['clang', '--driver-mode=cl', '--target=arm64-pc-windows-msvc', '/nologo', '/c', '/O2', '/Zl', '/W3',
             '/Gy', '/D_ARM64_', '/DWIN64', '/DWINVER=0x0A00', '/D_WIN32_WINNT=0x0A00', '/DNTDDI_VERSION=0x0A00000C',
             '/DUNICODE', '/D_UNICODE', '/clang:-Wno-nonportable-include-path',
             '/clang:-Werror=incompatible-pointer-types', '/clang:-Werror=implicit-function-declaration',
             '/clang:-Werror=int-conversion', '/clang:-ivfsoverlay', '/clang:' + str(overlay),
             '/I' + str(P), '/I' + str(W / 'MtkFm'), *['/imsvc' + str(p) for p in includes]]
    crt_obj = d / 'FmCrt.obj'
    run([*flags, '/GS-', '/clang:-ffreestanding', '/Tc' + str(P / 'FmCrt.c'), '/Fo' + str(crt_obj)])
    test_objs = []
    for f in LOGIC + TESTS:
        o = d / ('test-' + f.replace('.c', '.obj'))
        run([*flags, '/GS-', '/DFM_TEST_PE', '/Tc' + str(P / f), '/Fo' + str(o)])
        test_objs.append(o)
    test_image = B / 'FmRadioAppTests.exe'
    run([*Linker, '/nologo', '/machine:arm64', '/subsystem:native', '/entry:TestMain', '/nodefaultlib', '/opt:ref',
         '/noimplib', '/out:' + str(test_image), *test_objs, crt_obj])
    test_report = B / 'FmRadioApp-tests.json'
    run([python_with_unicorn(), W / 'test-request.py', test_image, '--test-name', 'FmRadioApp', '--report',
         test_report, '--production-source', P / 'FmCore.c', '--test-source', P / 'FmTest.c'])
    pe_checks = json.loads(test_report.read_text())['assertions']
    assert pe_checks == host_checks, ('host and ARM64 runs differ', host_checks, pe_checks)
    if args.test_only:
        print(f'FM radio logic: {host_checks} checks passed on the host and as ARM64 Windows code')
        raise SystemExit(0)

    # 3. The app.
    app_objs = []
    for f in LOGIC + APP:
        o = d / f.replace('.c', '.obj')
        run([*flags, '/GS', '/Tc' + str(P / f), '/Fo' + str(o)])
        app_objs.append(o)
    for f in ('FmRadio.rc', 'FmRadio.manifest', 'resource.h'):
        shutil.copyfile(P / f, d / f)
    write_icon(d / 'FmRadio.ico')
    res = d / 'FmRadio.res'
    run(['llvm-rc', '/C', '65001', '/FO', res, d / 'FmRadio.rc'], cwd=d)
    exe = B / 'FmRadio.exe'
    run([*Linker, '/nologo', '/machine:arm64', '/subsystem:windows,10.0', '/entry:FmEntry', '/nodefaultlib',
         '/opt:ref', '/opt:icf', '/dynamicbase', '/nxcompat', '/highentropyva', '/Brepro', '/noimplib',
         '/out:' + str(exe), *app_objs, crt_obj, res, *[sdk_lib / lib for lib in LIBS]])

    # 4. What the image must and must not contain.
    info = run(['llvm-readobj', '--file-headers', '--coff-imports', exe])
    assert 'IMAGE_FILE_MACHINE_ARM64' in info and 'IMAGE_SUBSYSTEM_WINDOWS_GUI' in info, 'not an ARM64 GUI image'
    dlls = {m.lower() for m in re.findall(r'Name: (\S+\.dll)', info, re.I)}
    assert dlls and dlls <= ALLOWED_DLLS, ('imports beyond the OS', sorted(dlls - ALLOWED_DLLS))
    data = exe.read_bytes()
    manifest = (P / 'FmRadio.manifest').read_bytes()
    assert manifest in data and b'PerMonitorV2' in manifest, 'manifest resource missing'
    assert 'FM 라디오'.encode('utf-16-le') in data, 'Korean string table missing'
    assert 'IMAGE_DLL_CHARACTERISTICS_NX_COMPAT' in info or 'NX_COMPAT' in info

    (B / 'FmRadio.ico').write_bytes((d / 'FmRadio.ico').read_bytes())
    shutil.copyfile(P / 'Install-FmRadio.cmd', B / 'Install-FmRadio.cmd')
    sources = sorted(p for p in P.iterdir() if p.is_file() and p.suffix in ('.c', '.h', '.rc', '.manifest', '.py'))
    report = {
        'status': 'passed',
        'state': 'ARM64 FmRadio.exe built without a C runtime; logic tested on the host and as ARM64 code; '
                 'not run on Windows',
        'host_checks': host_checks,
        'arm64_checks': pe_checks,
        'strings': string_count,
        'imports': sorted(dlls),
        'source_sha256': {str(p.relative_to(R)): sha(p) for p in sources + [W / 'MtkFm/MtkFmIo.h',
                                                                              W / 'test-request.py']},
        'artifacts': {p.name: {'bytes': p.stat().st_size, 'sha256': sha(p)}
                      for p in (exe, test_image, test_report, B / 'FmRadio.ico', B / 'Install-FmRadio.cmd')},
        'commands': commands,
        'not_covered': ['Win32 UI, MtkFm I/O thread and WASAPI audio thread run only on Windows',
                        'FM endpoint, headset jack and receiver behaviour need the device'],
        'device_access': False,
    }
    (B / 'fm-radio-app-verification.json').write_text(json.dumps(report, indent=2, ensure_ascii=False) + '\n')
    print(f'FmRadio.exe built ({exe.stat().st_size} bytes); {host_checks} logic checks passed on the host and as '
          'ARM64 Windows code')
