#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build and test the ARM64 UMDF2 SensorsCx sensor hub driver; never sign, install or open a device."""
import argparse
import contextlib
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

R = Path(__file__).resolve().parents[2]
W = R / 'Windows'
T = W / 'Toolchain'
P = Path(__file__).resolve().parent
UMDF_MINOR = 33

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--locked', action='store_true', help=argparse.SUPPRESS)
parser.add_argument('--compile-only', action='store_true')
parser.add_argument('--output-dir', type=Path, help='select a new artifact directory instead of Windows/Build')
args = parser.parse_args()
if args.output_dir and args.output_dir.exists():
    parser.error('output directory must not already exist')
if not args.locked:
    lock = R / 'Resources/Scripts/with-build-lock'
    os.execv(lock, [str(lock), 'MT6789', 'Build and verify Windows ARM64 UMDF2 sensor hub driver', '--',
                    sys.executable, __file__, '--locked', *sys.argv[1:]])
os.chdir(R)
B = ((args.output_dir if args.output_dir.is_absolute() else R / args.output_dir)
     if args.output_dir else W / 'Build')
B.mkdir(parents=True, exist_ok=args.output_dir is None)
Darwin = sys.platform == 'darwin'
Python = Path(sys.executable) if Darwin else R.parent / '.venv/bin/python'
Zig = os.environ.get('MTK_WINDOWS_ZIG')
Linker = [Zig, 'lld-link'] if Zig else ['lld-link']
wdk = T / 'microsoft.windows.wdk.arm64/c'
sdk = T / 'microsoft.windows.sdk.cpp/c'
sdk_lib = T / 'microsoft.windows.sdk.cpp.arm64/c/um/arm64'
crt = next((T / 'msvc-crt-headers').rglob('excpt.h')).parent
includes = [sdk / 'Include/10.0.26100.0/shared', sdk / 'Include/10.0.26100.0/um', sdk / 'Include/10.0.26100.0/ucrt',
            crt, wdk / 'Include/wdf/umdf/2.33', wdk / 'Include/10.0.26100.0/um/sensors/1.1']
commands = []


def run(command, quiet=False):
    command = [str(x) for x in command]
    commands.append(command)
    p = subprocess.run(command, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if p.returncode:
        print(p.stdout)
        raise SystemExit(p.returncode)
    if p.stdout and not quiet:
        print(p.stdout[-2500:], flush=True)
    return p.stdout


@contextlib.contextmanager
def workdir():
    folder = Path(tempfile.mkdtemp(prefix='sensors-umdf-', dir=B))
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


def sha(p):
    return hashlib.sha256(p.read_bytes()).hexdigest()


def image_value(image, map_text, symbol):
    """Read a 32-bit variable of a linked PE image through its linker map."""
    found = [int(f[2], 16) for f in (line.split() for line in map_text.splitlines())
             if len(f) >= 3 and re.fullmatch(r'[0-9A-Fa-f]{4}:[0-9A-Fa-f]{8}', f[0]) and f[1] == symbol]
    assert len(found) == 1, (symbol, found)
    data = image.read_bytes()
    pe = struct.unpack_from('<I', data, 0x3c)[0]
    count = struct.unpack_from('<H', data, pe + 6)[0]
    optsize = struct.unpack_from('<H', data, pe + 20)[0]
    base = struct.unpack_from('<Q', data, pe + 24 + 24)[0]
    rva = found[0] - base
    for index in range(count):
        off = pe + 24 + optsize + index * 40
        vsize, vaddr, rsize, raw = struct.unpack_from('<IIII', data, off + 8)
        if vaddr <= rva < vaddr + max(vsize, rsize):
            if rva - vaddr + 4 > rsize:
                return 0
            return struct.unpack_from('<I', data, raw + rva - vaddr)[0]
    raise AssertionError((symbol, hex(rva)))


def host_tests(work):
    for name, sources in (('ScpHubTest', ['ScpHub.c', 'ScpHubTest.c']),
                          ('SensorReportTest', ['SensorReport.c', 'SensorReportTest.c'])):
        exe = work / name
        run(['gcc', '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
             '-fno-sanitize-recover=all', *[P / s for s in sources], '-o', exe, '-lm'], quiet=True)
        print(run([exe]).strip())


with workdir() as d:
    overlay = d / 'includes.json'
    overlay.write_text(json.dumps({'version': 0, 'case-sensitive': False, 'roots': [
        {'type': 'directory', 'name': str(folder), 'contents': [
            {'type': 'file', 'name': str(p.relative_to(folder)), 'external-contents': str(p)}
            for p in folder.rglob('*') if p.is_file()]} for folder in includes]}))
    flags = ['clang', '--driver-mode=cl', '--target=arm64-pc-windows-msvc', '/nologo', '/c', '/O2', '/GS', '/Zl', '/W3',
             '/WX', '/Gy', '/D_ARM64_', '/DWIN64', '/DWINVER=0x0A00', '/D_WIN32_WINNT=0x0A00', '/DNTDDI_VERSION=0x0A00000C',
             '/DUMDF_USING_NTSTATUS', '/DUMDF_VERSION_MAJOR=2', f'/DUMDF_VERSION_MINOR={UMDF_MINOR}',
             '/DWDF_MAJOR_VERSION=2', f'/DWDF_MINOR_VERSION={UMDF_MINOR}',
             '/clang:-Wno-invalid-token-paste', '/clang:-Wno-nonportable-include-path', '/clang:-Wno-ignored-attributes',
             '/clang:-Wno-unknown-pragmas', '/clang:-Wno-pragma-pack',
             '/clang:-Werror=incompatible-pointer-types', '/clang:-fno-math-errno',
             '/clang:-ivfsoverlay', '/clang:' + str(overlay), *['/imsvc' + str(p) for p in includes]]
    objects = []
    for name in ('Driver.c', 'ScpHub.c', 'SensorReport.c'):
        obj = d / (Path(name).stem + '.obj')
        run([*flags, '/Tc' + str(P / name), '/Fo' + str(obj)])
        objects.append(obj)
    if args.compile_only:
        print('Sensor hub UMDF2 sources compiled with the ARM64 WDK headers')
        raise SystemExit(0)
    host_tests(d)
    runtime = d / 'Runtime.obj'
    run([*flags, '/Tc' + str(P / 'Runtime.c'), '/Fo' + str(runtime)])
    dll = B / 'MtkSensors.dll'
    map_file = d / 'MtkSensors.map'
    run([*Linker, '/nologo', '/threads:6', '/dll', '/machine:arm64', '/subsystem:windows,10.00', '/entry:SnsDllMain',
         '/nodefaultlib', '/opt:ref', '/Brepro', '/dynamicbase', '/nxcompat', '/noimplib', '/map:' + str(map_file),
         '/out:' + str(dll), *objects, runtime,
         wdk / 'Lib/wdf/umdf/ARM64/2.33/WdfDriverStubUm.lib',
         wdk / 'Lib/10.0.26100.0/um/ARM64/sensors/1.1/sensorscxstub.lib',
         sdk_lib / 'SensorsUtils.lib', sdk_lib / 'kernel32.Lib', sdk_lib / 'mincore.lib', sdk_lib / 'AdvAPI32.Lib', sdk_lib / 'ntdll.lib', sdk_lib / 'cfgmgr32.lib',
         sdk_lib / 'BufferOverflowU.lib', T / 'microsoft.windows.sdk.cpp.arm64/c/ucrt/arm64/ucrt.lib'])
    map_text = map_file.read_text(errors='strict')
    # wdffuncenum.h: UMDF_MINIMUM_VERSION_REQUIRED, else UMDF_VERSION_MINOR, else (ULONG)-1.
    minimum = image_value(dll, map_text, 'WdfMinimumVersionRequired')
    assert minimum == UMDF_MINOR, ('WdfMinimumVersionRequired', minimum)
    info = run(['xcrun', 'llvm-objdump', '--file-headers', '--private-headers', dll] if Darwin else
               ['llvm-readobj', '--file-headers', '--coff-imports', '--coff-exports', dll], quiet=True)
    assert ('file format coff-arm64' in info if Darwin else 'IMAGE_FILE_MACHINE_ARM64' in info) and 'DLL' in info
    assert Darwin or ('FxDriverEntryUm' in info and 'SensorsUtils' in info)
    assert 'ntoskrnl' not in info.lower() and 'wdfldr.sys' not in info.lower()
    test = B / 'MtkSensorsDriverTests.exe'
    test_objects = []
    for name in ('DriverTest.c', 'ScpHub.c', 'SensorReport.c'):
        obj = d / ('Test' + Path(name).stem + '.obj')
        run([*flags, '/GS-', '/Tc' + str(P / name), '/Fo' + str(obj)])
        test_objects.append(obj)
    run([*Linker, '/nologo', '/threads:6', '/machine:arm64', '/subsystem:native', '/entry:TestMain', '/nodefaultlib',
         '/opt:ref', '/export:MtkSensorsAssertionCount,DATA', '/noimplib', '/out:' + str(test), *test_objects])
    run([Python, W / 'test-request.py', test, '--test-name', 'MtkSensors', '--report', B / 'MtkSensors-driver-tests.json',
         '--production-source', P / 'Driver.c', '--test-source', P / 'DriverTest.c'])
    (B / 'MtkSensors.inf').write_bytes((P / 'MtkSensors.inf').read_bytes())
    sources = [P / n for n in ('Driver.c', 'Diagnostics.h', 'ScpHub.c', 'ScpHub.h', 'SensorReport.c', 'SensorReport.h',
                               'Runtime.c', 'DriverTest.c', 'ScpHubTest.c', 'SensorReportTest.c', 'MtkSensors.inf',
                               'build.py')] + [W / 'MtkSpm/ScpAwakeIo.h', W / 'test-request.py']
    report = {'status': 'passed',
              'state': 'ARM64 UMDF2 SensorsCx DLL and production callback harness built; unsigned and not installed',
              'umdf_minimum_version_required': minimum,
              'source_sha256': {str(p.relative_to(R)): sha(p) for p in sources},
              'artifacts': {p.name: {'path': str(p), 'bytes': p.stat().st_size, 'sha256': sha(p)}
                            for p in (dll, test, B / 'MtkSensors.inf')},
              'commands': commands, 'production_PE_headers_and_imports': info,
              'OS_runtime_executed': False, 'device_access': False}
    (B / 'mtksensors-verification.json').write_text(json.dumps(report, indent=2) + '\n')
    print('Sensor hub UMDF2 DLL built; host and ARM64 production callback tests passed; nothing installed')
