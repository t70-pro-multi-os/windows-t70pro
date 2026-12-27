#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile the SDK bridge and run offline .NET interop against fake controllers."""
import json
import os
from pathlib import Path
import subprocess
import tempfile

tests = Path(__file__).resolve().parent
app = tests.parent
windows = app.parent
tools = windows / 'Toolchain'
include = tools / 'microsoft.windows.sdk.cpp/c/Include/10.0.26100.0'
crt = next((tools / 'msvc-crt-include').rglob('vcruntime.h')).parent
dotnet = Path(os.environ.get('DOTNET_ROOT', Path.home() / 'work/dotnet'))
out = Path.home() / 'out'
out.mkdir(exist_ok=True)


def run(*cmd):
    p = subprocess.run(cmd, cwd=tmp, env=env, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if p.returncode:
        raise SystemExit(p.stdout or f'{cmd[0]} failed with {p.returncode}')
    return p.stdout


def latest(folder):
    return max(folder.glob('10.0.*'), key=lambda p: tuple(map(int, p.name.split('.'))))


with tempfile.TemporaryDirectory(prefix='cellular-bridge-', dir=out) as work:
    tmp = Path(work)
    env = dict(os.environ, TMPDIR=work, DOTNET_ROOT=str(dotnet), DOTNET_CLI_HOME=work,
               NUGET_PACKAGES=work, DOTNET_CLI_TELEMETRY_OPTOUT='1', DOTNET_NOLOGO='1',
               DOTNET_EnableDiagnostics='0', PYTHONDONTWRITEBYTECODE='1')
    # Compile the standalone production source against real Windows declarations.
    includes = [crt, include / 'shared', include / 'um', include / 'ucrt']
    overlay = tmp / 'sdk.json'
    overlay.write_text(json.dumps({'version': 0, 'case-sensitive': False, 'roots': [
        {'type': 'directory', 'name': str(d), 'contents': [
            {'type': 'file', 'name': str(p.relative_to(d)), 'external-contents': str(p)}
            for p in d.rglob('*') if p.is_file()]} for d in includes]}))
    flags = ['clang', '--driver-mode=cl', '--target=arm64-pc-windows-msvc', '/nologo',
             '/c', '/Zl', '/MT', '/O2', '/Gy', '/W4', '/WX', '/utf-8', '/D_ARM64_',
             '/DUNICODE', '/D_UNICODE', '/DWINVER=0x0A00', '/D_WIN32_WINNT=0x0A00',
             '/DNTDDI_VERSION=0x0A000010', '/clang:-Wno-nonportable-include-path',
             '/clang:-ivfsoverlay', '/clang:' + str(overlay), *['/imsvc' + str(d) for d in includes]]
    run(*flags, '/GS', '/Tc' + str(app / 'Bridge.c'), '/FoBridge.obj')
    info = run('llvm-readobj', '--file-headers', '--coff-directives', 'Bridge.obj')
    assert 'IMAGE_FILE_MACHINE_ARM64' in info
    for name in ('Start', 'Stop', 'Read', 'Call', 'Audio', 'Data', 'Send', 'Refresh', 'Receive'):
        assert '/export:cellular' + name.lower() in info.lower(), name
    print('Windows ARM64 bridge /W4 /WX and nine export directives passed', flush=True)

    # A standalone mock image exercises the Windows ABI under Unicorn.
    # Only the import-trapping harness loads this image.
    run(*flags, '/GS-', '/Tc' + str(tests / 'BridgeArm.c'), '/FoBridgeArm.obj')
    run(*flags, '/GS-', '/Tc' + str(app / 'CallLogic.c'), '/FoCallLogic.obj')
    cmt = next((tools / 'msvc-crt-desktop-arm64').rglob('libcmt.lib')).parent
    libs = tools / 'microsoft.windows.sdk.cpp.arm64/c'
    run('lld-link', '/nologo', '/machine:arm64', '/subsystem:native', '/entry:TestMain',
        '/nodefaultlib', '/opt:ref', '/noimplib', '/out:BridgeArm.exe', 'BridgeArm.obj',
        'CallLogic.obj', cmt / 'libcmt.lib', cmt / 'libvcruntime.lib',
        libs / 'ucrt/arm64/libucrt.lib', libs / 'um/arm64/kernel32.Lib')
    run(windows.parents[1] / '.venv/bin/python', '-B', windows / 'test-request.py',
        tmp / 'BridgeArm.exe', '--test-name', 'CellularBridge',
        '--production-source', app / 'Bridge.c', '--production-source', app / 'CallLogic.c',
        '--test-source', tests / 'BridgeFake.c', '--test-source', tests / 'BridgeArm.c',
        '--report', tmp / 'BridgeArm.json')
    print('Windows ARM64 simulated bridge commands and callbacks passed', flush=True)

    # Compile the same C bridge and real number validation on Linux. Only
    # Win32 types and device-facing APIs are supplied by the test harness.
    shim = tmp / 'host.json'
    shim.write_text(json.dumps({'version': 0, 'roots': [
        {'type': 'file', 'name': str(tmp / 'windows.h'), 'external-contents': str(tests / 'BridgeHost.h')}]}))
    run('clang', '-std=c11', '-Wall', '-Wextra', '-Werror', '-fshort-wchar', '-fPIC',
        '-shared', '-Wl,-z,defs', '-ivfsoverlay', shim, '-I', tmp, app / 'Bridge.c',
        app / 'CallLogic.c', tests / 'BridgeFake.c', '-o', 'Cellular.Native.dll')

    # Invoke the installed SDK compiler offline with its own reference pack.
    compiler = latest(dotnet / 'sdk') / 'Roslyn/bincore/csc.dll'
    refs = latest(dotnet / 'packs/Microsoft.NETCore.App.Ref') / 'ref/net10.0'
    runtime = latest(dotnet / 'shared/Microsoft.NETCore.App')
    run(dotnet / 'dotnet', compiler, '/nologo', '/noconfig', '/nostdlib+', '/unsafe-',
        '/warnaserror+', '/nullable:enable', '/target:exe', '/out:BridgeTest.dll',
        *['/reference:' + str(lib) for lib in sorted(refs.glob('*.dll'))],
        app / 'PhoneInterop.cs', app / 'SystemCallTarget.cs', tests / 'BridgeTest.cs')
    (tmp / 'BridgeTest.runtimeconfig.json').write_text(json.dumps({'runtimeOptions': {
        'tfm': 'net10.0', 'framework': {'name': 'Microsoft.NETCore.App', 'version': runtime.name}}}))
    print(run(dotnet / 'dotnet', tmp / 'BridgeTest.dll').strip())
