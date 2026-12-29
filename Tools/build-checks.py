#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Cross-build the standalone Windows diagnostics with the existing SDK and static CRT."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
TOOLS = HERE.parent / 'Toolchain'
SDK = TOOLS / 'microsoft.windows.sdk.cpp/c/Include/10.0.26100.0'
TARGETS = {
    'arm64': ('arm64', '_ARM64_'),
    'x64': ('x86_64', '_AMD64_'),
    'x86': ('i686', '_X86_'),
}
CHECKS = {
    'T70TpmCheck.c': ('cfgmgr32', 'advapi32', 'tbs'),
    'T70DeviceCheck.cpp': ('cfgmgr32', 'advapi32', 'user32', 'gdi32', 'shell32', 'pdh', 'd3d11', 'd2d1', 'dwmapi'),
    'T70CameraPreference.c': ('setupapi', 'cfgmgr32'),
    'T70GraphicsCheck.cpp': ('user32', 'gdi32', 'dwmapi', 'ddraw', 'dxguid', 'd3d9', 'd3d11', 'd3d12', 'd3dcompiler', 'dxgi',
                             'd2d1', 'ole32', 'wtsapi32'),
}
# Not a check for the tablet: the same steps on a virtual adapter.
VIRTUAL_GPU = '../Tests/VirtualPc/guest/virtual-gpu.cpp'
LIBS = {**CHECKS, VIRTUAL_GPU: CHECKS['T70GraphicsCheck.cpp']}


def build(out, sources, arch):
    cpu, define = TARGETS[arch]
    suffix = '' if arch == 'arm64' else '-' + arch
    libroot = TOOLS / ('microsoft.windows.sdk.cpp.' + arch) / 'c'
    crt = next((TOOLS / ('msvc-crt-desktop-' + arch)).rglob('libcmt.lib')).parent
    includes = [next((TOOLS / 'msvc-crt-include').rglob('vcruntime.h')).parent,
                SDK / 'shared', SDK / 'um', SDK / 'ucrt']
    libs = {p.name.lower(): p for p in (libroot / 'um' / arch).iterdir()}
    with tempfile.TemporaryDirectory(dir=out, prefix='check-') as tmp:
        work = Path(tmp)
        overlay = work / 'headers.json'
        overlay.write_text(json.dumps({'version': 0, 'case-sensitive': False, 'roots': [
            {'type': 'directory', 'name': str(d), 'contents': [
                {'type': 'file', 'name': str(f.relative_to(d)), 'external-contents': str(f)}
                for f in d.rglob('*') if f.is_file()]} for d in includes]}))
        for name in sources:
            src = HERE / name
            obj = work / (src.stem + '.obj')
            exe = work / (src.stem + suffix + '.exe')
            subprocess.run(['clang', '--driver-mode=cl', '--target=' + cpu + '-pc-windows-msvc',
                            '/nologo', '/c', '/Zl', '/W4', '/WX', '/O2', '/MT', '/GS', '/Gy', '/utf-8',
                            '/D' + define, '/DUNICODE', '/D_UNICODE', '/DWINVER=0x0A00',
                            '/DNTDDI_VERSION=0x0A000010', '/clang:-Wno-nonportable-include-path',
                            '/clang:-ivfsoverlay', '/clang:' + str(overlay), *('/imsvc' + str(d) for d in includes),
                            ('/Tp' if src.suffix == '.cpp' else '/Tc') + str(src), '/Fo' + str(obj)],
                           cwd=work, env=dict(os.environ, TMPDIR=tmp), check=True)
            gui = name == 'T70DeviceCheck.cpp'
            subsystem, entry = ('windows', 'wWinMainCRTStartup') if gui else ('console', 'wmainCRTStartup')
            subprocess.run(['lld-link', '/machine:' + arch, '/subsystem:' + subsystem + ',10.0', '/nodefaultlib',
                            '/entry:' + entry, '/opt:ref', '/dynamicbase', '/nxcompat', '/Brepro',
                            '/manifest:no', '/out:' + str(exe), obj, libs['kernel32.lib'],
                            *(libs[lib + '.lib'] for lib in LIBS[name]), crt / 'libcmt.lib',
                            crt / 'libvcruntime.lib', libroot / 'ucrt' / arch / 'libucrt.lib'], cwd=work, check=True)
            print(exe.name, exe.stat().st_size, 'bytes')
        for name in sources:
            exe = work / (Path(name).stem + suffix + '.exe')
            exe.replace(out / exe.name)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output-dir', type=Path, required=True)
    parser.add_argument('--only', choices=list(CHECKS))
    parser.add_argument('--emulated', action='store_true', help='also build the x64 and x86 graphics checks')
    parser.add_argument('--virtual-gpu', action='store_true', help='build only what verify-graphics-driver.py runs')
    args = parser.parse_args()
    sources = [VIRTUAL_GPU] if args.virtual_gpu else [args.only] if args.only else list(CHECKS)
    target = args.output_dir.resolve()
    target.mkdir(parents=True, exist_ok=True)
    # Keep the last complete set if any architecture fails to compile.
    with tempfile.TemporaryDirectory(dir=target, prefix='checks-') as tmp:
        stage = Path(tmp)
        build(stage, sources, 'arm64')
        if args.virtual_gpu:
            for arch in ('x64', 'x86'):
                build(stage, sources, arch)
        if args.emulated and 'T70GraphicsCheck.cpp' in sources:
            for arch in ('x64', 'x86'):
                build(stage, ['T70GraphicsCheck.cpp'], arch)
        if args.emulated and not args.only and not args.virtual_gpu:
            script = HERE / 'Check-T70.cmd'
            (stage / script.name).write_bytes(script.read_bytes().replace(b'\r\n', b'\n').replace(b'\n', b'\r\n'))
            # These collectors are optional and never auto-started by Check-T70.
            for kind in ('Cpu', 'Display'):
                for ext in ('cmd', 'ps1'):
                    item = HERE / f'Collect-T70{kind}.{ext}'
                    (stage / item.name).write_bytes(item.read_bytes())
            for ext in ('cmd', 'ps1'):
                media = HERE / f'Test-T70Media.{ext}'
                (stage / media.name).write_bytes(media.read_bytes())
            camera = HERE / 'Set-T70RearCamera.cmd'
            (stage / camera.name).write_bytes(camera.read_bytes())
            entries = [f'{hashlib.sha256(item.read_bytes()).hexdigest()}  {item.name}\n'
                       for item in sorted(stage.iterdir())]
            (stage / 'Checks.sha256').write_text(''.join(entries), encoding='ascii')
        for item in stage.iterdir():
            item.replace(target / item.name)
