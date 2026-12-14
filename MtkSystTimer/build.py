#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the always-on timer HAL extension package and run its host tests.

usage: build.py OUTPUT_DIR [--test]
Writes OUTPUT_DIR/MtkSystTimer/{HalExtMtkSyst.dll,MtkSystTimer.inf}. Unsigned:
the image needs an embedded signature whose certificate carries the HAL
extension EKU 1.3.6.1.4.1.311.61.5.1 (Windows/Sign-TestDrivers.ps1 adds it).
"""
from pathlib import Path
import hashlib, json, shutil, subprocess, sys, tempfile

here = Path(__file__).resolve().parent
root = here.parent.parent
out = Path(sys.argv[1]).resolve()
test = '--test' in sys.argv[2:]
t = here.parent / 'Toolchain'
wdk = t / 'microsoft.windows.wdk.arm64/c'
sdk = t / 'microsoft.windows.sdk.cpp/c'
crt = next((t / 'msvc-crt-headers').rglob('excpt.h')).parent
includes = [wdk / 'Include/10.0.26100.0/km', wdk / 'Include/10.0.26100.0/shared',
            sdk / 'Include/10.0.26100.0/shared', sdk / 'Include/10.0.26100.0/ucrt',
            sdk / 'Include/10.0.26100.0/um', crt]
work = out / 'MtkSystTimer-build'
package = out / 'MtkSystTimer'
for folder in (work, package):
    shutil.rmtree(folder, ignore_errors=True)
    folder.mkdir(parents=True)

if test:
    with tempfile.TemporaryDirectory(prefix='systtimer-', dir=work) as tmp:
        exe = Path(tmp) / 'SystTimerCoreTests'
        subprocess.run(['clang' if sys.platform == 'darwin' else 'gcc', '-std=c11', '-O1', '-g',
                        '-Wall', '-Wextra', '-Werror', '-DSYST_HOST_TEST=1',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        str(here / 'SystTimerCore.c'), str(here / 'SystTimerCoreTest.c'),
                        '-o', str(exe)], check=True)
        print(subprocess.check_output([str(exe)], text=True).strip())

# Case-insensitive view of Microsoft's headers on a case-sensitive host.
roots = [{'type': 'directory', 'name': str(f), 'contents': [
    {'type': 'file', 'name': str(p.relative_to(f)), 'external-contents': str(p)}
    for p in f.rglob('*') if p.is_file()]} for f in includes]
overlay = work / 'overlay.json'
overlay.write_text(json.dumps({'version': 0, 'case-sensitive': False, 'roots': roots}))
flags = ['clang-cl', '--target=arm64-pc-windows-msvc', '/nologo', '/c', '/kernel', '/O2', '/GS-',
         '/Zl', '/W4', '/WX', '/D_ARM64_', '/DWIN64', '/DWINVER=0x0A00', '/D_WIN32_WINNT=0x0A00',
         '/clang:-Wno-invalid-token-paste', '/clang:-Wno-nonportable-include-path',
         '/clang:-Wno-ignored-attributes', '/clang:-ivfsoverlay', '/clang:' + str(overlay),
         '/I' + str(root / 'Silicon/MediaTek/MediaTekPkg/Include')]
flags += ['/imsvc' + str(p) for p in includes]
objects = []
for source in (here / 'HalExtension.c', here / 'SystTimerCore.c'):
    obj = work / (source.stem + '.obj')
    subprocess.run(flags + [str(source), '/Fo' + str(obj)], check=True)
    objects.append(str(obj))
lib = wdk / 'Lib/10.0.26100.0/km/ARM64'
dll = package / 'HalExtMtkSyst.dll'
# HalExtensionInit comes from halextlib: it validates the HAL interface and
# exports nothing else the HAL needs beyond AddResourceGroup.
subprocess.run(['lld-link', '/nologo', '/dll', '/driver', '/machine:arm64',
                '/subsystem:native,10.00', '/entry:HalExtensionInit', '/nodefaultlib', '/opt:ref',
                '/out:' + str(dll), *objects, str(lib / 'halextlib.lib'),
                str(lib / 'bufferoverflowfastfailk.lib'), str(lib / 'ntoskrnl.lib')], check=True)
shutil.copy2(here / 'MtkSystTimer.inf', package / 'MtkSystTimer.inf')
for leftover in package.glob('*.lib'):
    leftover.unlink()
image = dll.read_bytes()
pe = int.from_bytes(image[0x3c:0x40], 'little')
assert image[pe:pe + 4] == b'PE\0\0' and int.from_bytes(image[pe + 4:pe + 6], 'little') == 0xAA64
report = {'package': str(package), 'dll_bytes': len(image),
          'dll_sha256': hashlib.sha256(image).hexdigest(), 'host_tests': test}
(out / 'MtkSystTimer.json').write_text(json.dumps(report, indent=2) + '\n')
shutil.rmtree(work)
print('MtkSystTimer package:', package, len(image), 'bytes')
