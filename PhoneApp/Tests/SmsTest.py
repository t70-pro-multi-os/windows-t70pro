#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline SMS checks only. No Windows process, device, service or real messages."""
import json
import os
from pathlib import Path
import subprocess
import tempfile

tests = Path(__file__).resolve().parent
app = tests.parent
windows = app.parent
tc = windows / 'Toolchain'
sdk = tc / 'microsoft.windows.sdk.cpp/c/Include/10.0.26100.0'
libs = tc / 'microsoft.windows.sdk.cpp.arm64/c/um/arm64'
crt = next((tc / 'msvc-crt-include').rglob('vcruntime.h')).parent
cmt = next((tc / 'msvc-crt-desktop-arm64').rglob('libcmt.lib')).parent
ucrt = tc / 'microsoft.windows.sdk.cpp.arm64/c/ucrt/arm64'
out = Path.home() / 'out/cellular'
out.parent.mkdir(parents=True, exist_ok=True)


def run(*cmd):
    subprocess.run(cmd, cwd=tmp, env=env, check=True)


with tempfile.TemporaryDirectory(prefix="cellular-sms-", dir=out.parent) as folder:
    tmp = Path(folder)
    env = dict(os.environ, TMPDIR=folder, PYTHONDONTWRITEBYTECODE='1')
    run('gcc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-pedantic', '-g', '-O1',
        '-fsanitize=address,undefined', '-fno-sanitize-recover=all', app / 'SmsPdu.c',
        tests / 'SmsPduTest.c', '-o', tmp / 'host')
    run(tmp / 'host')

    includes = [crt, sdk / 'shared', sdk / 'um', sdk / 'ucrt']
    overlay = tmp / 'sdk.json'
    overlay.write_text(json.dumps({'version': 0, 'case-sensitive': False, 'roots': [
        {'type': 'directory', 'name': str(d), 'contents': [
            {'type': 'file', 'name': str(p.relative_to(d)), 'external-contents': str(p)}
            for p in d.rglob('*') if p.is_file()]} for d in includes]}))
    cc = ['clang', '--driver-mode=cl', '--target=arm64-pc-windows-msvc', '/nologo',
          '/c', '/Zl', '/MT', '/O2', '/Gy', '/W4', '/WX', '/utf-8', '/D_ARM64_',
          '/DUNICODE', '/D_UNICODE', '/DWINVER=0x0A00', '/D_WIN32_WINNT=0x0A00',
          '/DNTDDI_VERSION=0x0A000010', '/clang:-Wno-nonportable-include-path',
          '/clang:-ivfsoverlay', '/clang:' + str(overlay), *['/imsvc' + str(d) for d in includes]]
    link = ['lld-link', '/nologo', '/machine:arm64', '/nodefaultlib', '/opt:ref', '/noimplib',
            cmt / 'libcmt.lib', cmt / 'libvcruntime.lib', ucrt / 'libucrt.lib',
            *[libs / f for f in ('kernel32.Lib', 'User32.Lib', 'AdvAPI32.Lib', 'SetupAPI.Lib',
                                 'Ole32.Lib', 'OleAut32.Lib', 'Uuid.Lib', 'mbnapi_uuid.lib', 'cfgmgr32.lib')]]
    for name in ('Sms', 'SmsPdu', 'SmsSim'):
        run(*cc, '/GS', '/Tc' + str(app / (name + '.c')), '/Fo' + name + '.obj')
    # Force all public entry points into the link. This probe is never loaded.
    run(*link, '/dll', '/noentry', '/out:probe.dll', 'Sms.obj', 'SmsPdu.obj', 'SmsSim.obj',
        *['/export:Sms' + name for name in ('Start', 'Refresh', 'Send', 'SendOn', 'SendChecked', 'Display', 'Stop')])
    print('SMS production ARM64 compile and link passed', flush=True)

    run(*cc, '/GS-', '/Tc' + str(tests / 'SmsMbnTest.c'), '/Fo:mock.obj')
    python = windows.parents[1] / '.venv/bin/python'
    for entry, name in [('TestMain', 'SmsMbn'), ('TestSim', 'SmsSim')]:
        image = tmp / (name + '.exe')
        run(*link, '/subsystem:native', '/entry:' + entry, '/out:' + str(image), 'mock.obj', 'SmsPdu.obj')
        run(python, '-B', windows / 'test-request.py', image, '--test-name', name,
            '--production-source', app / 'Sms.c', '--production-source', app / 'SmsPdu.c',
            '--production-source', app / 'SmsSim.c', '--test-source', tests / 'SmsFake.h',
            '--test-source', tests / 'SmsMbnTest.c', '--report', tmp / (name + '.json'))
    print('SMS ARM64 mocked dual SIM, MBN and UI checks passed')
