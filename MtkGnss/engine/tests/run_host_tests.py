#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build and run the MNL host tests on a Linux AArch64 machine.

    run_host_tests.py --libmnl PATH --config-dir DIR --work-dir NEW_DIR

PATH is a staged stock libmnl.so and DIR holds the stock MNL_Config.xml;
both are only read. NEW_DIR must not exist; the tests write their data
directories and the image dump there, and it is removed after a pass
unless --keep is given.

Runs:
  1. MnlPortableTest: printf/scanf engine, AAPCS64 thunks, strtod, and every
     expectation checked against glibc;
  2. MnlHostTest: loader, import binding, page protections, direct export
     calls, path mapping, start/stop/destroy against a silent mock channel
     (L1, L5 requested, small MaxWrite), lower reset, abort unwinding;
  3. check_relocations.py: the mapped image against the ELF file.
"""
import argparse
import platform
import shutil
import subprocess
import sys
from pathlib import Path

ENGINE = Path(__file__).resolve().parents[1]
ENGINE_SOURCES = ('MnlAsm.c', 'MnlElf.c', 'MnlFormat.c', 'MnlSync.c', 'MnlPlatformPosix.c', 'MnlShimTable.c',
                  'MnlShimThread.c', 'MnlShimLibc.c', 'MnlShimIo.c', 'MnlHost.c')
CFLAGS = ['-O2', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-fno-strict-aliasing']


def run(command, timeout):
    print('+', ' '.join(str(c) for c in command), flush=True)
    result = subprocess.run([str(c) for c in command], timeout=timeout)
    if result.returncode:
        raise SystemExit('failed with %d: %s' % (result.returncode, command[0]))


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--libmnl', type=Path, required=True)
    parser.add_argument('--config-dir', type=Path, required=True)
    parser.add_argument('--work-dir', type=Path, required=True)
    parser.add_argument('--cc', default='clang')
    parser.add_argument('--keep', action='store_true')
    args = parser.parse_args()
    if platform.system() != 'Linux' or platform.machine() not in ('aarch64', 'arm64'):
        raise SystemExit('the host tests run libmnl natively and need Linux on AArch64')
    if not (args.config_dir / 'MNL_Config.xml').is_file():
        raise SystemExit('%s has no MNL_Config.xml' % args.config_dir)
    work = args.work_dir.resolve()
    work.mkdir(parents=True, exist_ok=False)
    data = work / 'data'
    data.mkdir()
    portable = work / 'MnlPortableTest'
    host = work / 'MnlHostTest'
    run([args.cc, *CFLAGS, '-o', portable, ENGINE / 'tests/MnlPortableTest.c', ENGINE / 'MnlFormat.c',
         ENGINE / 'MnlAsm.c'], 300)
    run([args.cc, *CFLAGS, '-Wno-missing-field-initializers', '-o', host, ENGINE / 'tests/MnlHostTest.c',
         *[ENGINE / s for s in ENGINE_SOURCES], '-lpthread', '-lm'], 300)
    run([portable], 120)
    run([host, args.libmnl.resolve(), args.config_dir.resolve(), data], 300)
    run([sys.executable, '-I', ENGINE / 'tests/check_relocations.py', args.libmnl.resolve(), data], 120)
    print('MNL host tests passed')
    if not args.keep:
        shutil.rmtree(work)


if __name__ == '__main__':
    main()
