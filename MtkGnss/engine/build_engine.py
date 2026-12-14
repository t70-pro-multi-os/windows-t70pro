#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the MNL host engine for the ARM64 UMDF2 GNSS DLL.

Windows/MtkGnss/build.py calls compile_engine() with its own clang-cl flags
and adds LIBRARIES to its link. Run directly, this script compiles the
engine with the same flags, links it into a check DLL to prove the import
closure, and builds and runs the portable tests (loader, formatter and the
AAPCS64 thunks compiled for arm64-pc-windows-msvc) under Unicorn:

    build_engine.py --libmnl PATH [--output-dir DIR]

It never signs, installs or opens a device. The libmnl copy is only read.
"""
import argparse
import contextlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ENGINE = Path(__file__).resolve().parent
SOURCES = ('MnlHost.c', 'MnlElf.c', 'MnlFormat.c', 'MnlAsm.c', 'MnlSync.c', 'MnlPlatformWin.c',
           'MnlShimTable.c', 'MnlShimThread.c', 'MnlShimLibc.c', 'MnlShimIo.c', 'MnlRuntimeWin.c')
# Import libraries the DLL link needs in addition to kernel32 and ucrt,
# relative to the SDK's um/arm64 directory (WaitOnAddress family).
LIBRARIES = ('synchronization.lib',)
# Exports of the engine; the provider links them statically.
EXPORTS = ('MnlHostCreate', 'MnlHostStart', 'MnlHostStop', 'MnlHostInjectTime', 'MnlHostInjectLocation',
           'MnlHostDeleteAidingData', 'MnlHostGetDiag', 'MnlHostDestroy')
# DLLs the engine may import from; anything else is a link mistake.
ALLOWED_DLLS = ('kernel32.dll', 'api-ms-win-core-synch-l1-2-0.dll', 'ntdll.dll')
ALLOWED_DLL_PREFIXES = ('api-ms-win-crt-',)


def compile_engine(run, flags, workdir):
    """Compiles every engine source with FLAGS (clang-cl, ARM64 user mode)
    into WORKDIR and returns the object paths."""
    objects = []
    for name in SOURCES:
        obj = Path(workdir) / (Path(name).stem + '.obj')
        run([*flags, '/clang:-Wno-unused-parameter', '/Tc' + str(ENGINE / name), '/Fo' + str(obj)])
        objects.append(obj)
    return objects


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--locked', action='store_true', help=argparse.SUPPRESS)
    parser.add_argument('--libmnl', type=Path, required=True, help='staged stock libmnl.so (read only)')
    parser.add_argument('--output-dir', type=Path, help='new directory for the check artifacts')
    args = parser.parse_args()
    repo = ENGINE.parents[2]
    if not args.locked:
        lock = repo / 'Resources/Scripts/with-build-lock'
        os.execv(lock, [str(lock), 'MT6789', 'Build and test the MNL host engine for Windows ARM64', '--',
                        sys.executable, __file__, '--locked', *sys.argv[1:]])
    out = args.output_dir.resolve() if args.output_dir else Path(tempfile.mkdtemp(prefix='mnl-engine-'))
    if args.output_dir:
        out.mkdir(parents=True, exist_ok=False)
    try:
        build(args, repo, out)
    finally:
        if not args.output_dir:
            shutil.rmtree(out, True)


def build(args, repo, out):
    tool = repo / 'Windows/Toolchain'
    zig = os.environ.get('MTK_WINDOWS_ZIG')
    linker = [zig, 'lld-link'] if zig else ['lld-link']
    wdk = tool / 'microsoft.windows.wdk.arm64/c'
    sdk = tool / 'microsoft.windows.sdk.cpp/c'
    sdk_lib = tool / 'microsoft.windows.sdk.cpp.arm64/c/um/arm64'
    ucrt_lib = tool / 'microsoft.windows.sdk.cpp.arm64/c/ucrt/arm64/ucrt.lib'
    crt = next((tool / 'msvc-crt-headers').rglob('excpt.h')).parent
    includes = [sdk / 'Include/10.0.26100.0/shared', sdk / 'Include/10.0.26100.0/um',
                sdk / 'Include/10.0.26100.0/ucrt', crt, wdk / 'Include/wdf/umdf/2.33']

    def run(command):
        command = [str(x) for x in command]
        result = subprocess.run(command, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        if result.returncode:
            print(result.stdout)
            raise SystemExit(result.returncode)
        return result.stdout

    with contextlib.ExitStack() as stack:
        work = Path(tempfile.mkdtemp(prefix='work-', dir=out))
        stack.callback(shutil.rmtree, work, True)
        overlay = work / 'includes.json'
        overlay.write_text(json.dumps({'version': 0, 'case-sensitive': False, 'roots': [
            {'type': 'directory', 'name': str(folder), 'contents': [
                {'type': 'file', 'name': str(p.relative_to(folder)), 'external-contents': str(p)}
                for p in folder.rglob('*') if p.is_file()]} for folder in includes]}))
        # the clang-cl flags of Windows/MtkGnss/build.py
        flags = ['clang', '--driver-mode=cl', '--target=arm64-pc-windows-msvc', '/nologo', '/c', '/O2', '/GS', '/Zl',
                 '/W3', '/Gy', '/D_ARM64_', '/DWIN64', '/DWINVER=0x0A00', '/D_WIN32_WINNT=0x0A00',
                 '/DNTDDI_VERSION=0x0A00000C', '/DUMDF_USING_NTSTATUS', '/DUMDF_VERSION_MAJOR=2',
                 '/DUMDF_VERSION_MINOR=33', '/DWDF_MAJOR_VERSION=2', '/DWDF_MINOR_VERSION=33',
                 '/clang:-Wno-invalid-token-paste', '/clang:-Wno-nonportable-include-path',
                 '/clang:-Wno-ignored-attributes', '/clang:-Werror=incompatible-pointer-types',
                 '/clang:-ivfsoverlay', '/clang:' + str(overlay),
                 '/I' + str(repo / 'Silicon/MediaTek/MediaTekPkg/Include'), *['/imsvc' + str(p) for p in includes]]
        objects = compile_engine(run, flags, work)
        runtime = work / 'Runtime.obj'
        run([*flags, '/Tc' + str(ENGINE.parent / 'Runtime.c'), '/Fo' + str(runtime)])
        dll = out / 'MnlEngineCheck.dll'
        run([*linker, '/nologo', '/dll', '/noentry', '/machine:arm64', '/subsystem:windows,10.00', '/nodefaultlib',
             '/opt:ref', '/Brepro', '/dynamicbase', '/nxcompat', '/noimplib', '/out:' + str(dll),
             *['/export:' + e for e in EXPORTS], *objects, runtime,
             sdk_lib / 'kernel32.Lib', sdk_lib / 'ntdll.lib', sdk_lib / 'BufferOverflowU.lib',
             *[sdk_lib / name for name in LIBRARIES], ucrt_lib])
        info = run(['llvm-readobj', '--coff-imports', '--coff-exports', dll])
        dlls = sorted({line.split(':', 1)[1].strip().lower() for line in info.splitlines()
                       if line.strip().startswith('Name:') and line.strip().lower().endswith('.dll')})
        unexpected = [d for d in dlls if d not in ALLOWED_DLLS and not d.startswith(ALLOWED_DLL_PREFIXES)]
        if unexpected:
            raise SystemExit('engine DLL imports from unexpected DLLs: %s' % unexpected)
        print('engine links for ARM64 user mode; imports from', ', '.join(dlls))

        # portable tests: no imports, run under Unicorn
        test_flags = [f for f in flags if f != '/GS'] + ['/GS-']
        test_objects = []
        for source in ('MnlElf.c', 'MnlFormat.c', 'MnlAsm.c', 'tests/MnlPortableTest.c'):
            obj = work / ('t-' + Path(source).stem + '.obj')
            run([*test_flags, '/clang:-Wno-unused-parameter', '/Tc' + str(ENGINE / source), '/Fo' + str(obj)])
            test_objects.append(obj)
        exe = out / 'MnlPortableTest.exe'
        run([*linker, '/nologo', '/machine:arm64', '/subsystem:native', '/entry:TestMain', '/nodefaultlib',
             '/opt:ref', '/noimplib', '/base:0x140000000', '/out:' + str(exe),
             '/export:MnlTestState,DATA', *test_objects])
        venv = repo.parent / '.venv/bin/python'
        python = venv if sys.platform != 'darwin' and venv.exists() else sys.executable
        print(run([python, ENGINE / 'tests/unicorn_run.py', exe, args.libmnl.resolve()]), end='')


if __name__ == '__main__':
    main()
