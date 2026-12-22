#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Function names and source lines for the drivers of a set that is already built.

A set keeps no .map or .pdb (build-signed-update.py deletes its build folder), but its builds
repeat exactly: /Brepro, a pinned toolchain and the commits in build-report.json. This takes that
source state out of the repositories (git archive; nothing in them is changed), builds it again in
a scratch folder, and for every image that comes out the same as the set's file it puts a .pdb
and the .map into the symbol store read-dump.py uses.

    set-symbols.py --set ~/out/t70-woaupdate-20261222u --store STORE --work ~/scratch/NAME [--only MtkAudio ...]

Runs on the builder. Compiler and linker are reached through two wrappers in WORK/bin. Debug
information changes what clang emits (a constant more in .rdata of MtkAudio.sys), so the build's
own objects stay as they are: the compiler wrapper makes every object a second time with /Z7 in
WORK/sym/obj, and the linker wrapper links those a second time with /debug. A driver's symbols
are stored when the build's own image equals the set's file in every section: its .map, and
the PDB when the second image has the same sections with the same code but for the distances to
data and to other sections; read-dump.py places that PDB's sections where the set's image has
them.
"""
import argparse
import json
import os
import runpy
import shutil
import struct
import subprocess
import sys
from pathlib import Path

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from winpe import Image  # noqa: E402

REPO = HERE.parents[3]                                      # Mu-Silicium
COMPILER = '''#!/usr/bin/env python3
import os, subprocess, sys
name, args = os.path.basename(sys.argv[0]), sys.argv[1:]
real = next(p for d in os.environ['PATH'].split(':')[1:] for p in [os.path.join(d, name)] if os.access(p, os.X_OK))
cl = name == 'clang-cl' or '--driver-mode=cl' in args
if (cl or any(a.startswith('--target=arm64-pc-windows') for a in args)) and ('/c' if cl else '-c') in args:
    # __FILE__ as in the set's build, which ran in the repository; a mapped path would get backslashes
    args += [('/clang:' if cl else '') + a for a in ('-ffile-prefix-map=' + os.environ['T70_SOURCE_MAP'], '-fno-file-reproducible')]
    at = next((i for i, a in enumerate(args) if a.startswith('/Fo') or a == '-o'), None)
    if at is not None:
        given = args[at + 1] if args[at] == '-o' else args[at][3:]
        path = os.environ['T70_SYMBOLS'] + '/obj' + os.path.abspath(given) + ('/' if given.endswith('/') else '')
        os.makedirs(os.path.dirname(path), exist_ok=True)
        twin = args[:at] + (['-o', path] + args[at + 2:] if args[at] == '-o' else ['/Fo' + path] + args[at + 1:])
        subprocess.call([real] + twin + (['/Z7'] if cl else ['-g', '-gcodeview']), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
os.execv(real, [real] + args)
'''
LINKER = '''#!/usr/bin/env python3
import os, subprocess, sys
args = sys.argv[1:]
real = next(p for d in os.environ['PATH'].split(':')[1:] for p in [os.path.join(d, 'lld-link')] if os.access(p, os.X_OK))
code = subprocess.call([real] + args)
out = next((a[5:] for a in args if a.lower().startswith('/out:')), '')
if code == 0 and out.lower().endswith(('.sys', '.dll')):
    # The same link from the objects with debug information; /debug alone would switch /opt:ref off.
    folder = os.environ['T70_SYMBOLS']
    twin = lambda a: folder + '/obj' + os.path.abspath(a)
    rest = [twin(a) if os.path.isfile(twin(a)) else a for a in args if not a.lower().startswith(('/out:', '/map:'))]
    name = os.path.basename(out)
    subprocess.call([real, '/opt:ref', *rest, '/debug', f'/pdb:{folder}/{name[:-4]}.pdb', f'/out:{folder}/{name}'],
                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
sys.exit(code)
'''
# ARM64 instructions that carry the distance to data: (mask, kind, bits of the distance).
MOVED = ((0x1F000000, 0x10000000, 0x60FFFFE0),              # adr, adrp
         (0x1F800000, 0x11000000, 0x007FFC00),              # add or sub of a 12-bit constant
         (0x3B000000, 0x39000000, 0x003FFC00),              # load or store with a 12-bit offset
         (0x3B000000, 0x18000000, 0x00FFFFE0))              # load of a literal


def run(*command, **options):
    return subprocess.run([str(c) for c in command], text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, **options)


def sections(path):
    """(image, [(section, bytes, holds code)]) of an image file."""
    image, data = Image.file(path), Path(path).read_bytes()
    return image, [(name, data[at:at + size], bool(chars & 0x20000000)) for name, _, _, at, size, chars in image.sections]


def same_code(first, second):
    """Whether two code sections hold the same instructions, apart from the distances to data
    and to other sections."""
    def leaves(at, word):                                   # a branch out of the section
        return word & 0x7C000000 == 0x14000000 and not 0 <= at + ((word & 0x3FFFFFF ^ 0x2000000) - 0x2000000) * 4 < len(first)
    return len(first) == len(second) and all(
        a == b or any(a & mask == kind and not (a ^ b) & ~field & 0xFFFFFFFF for mask, kind, field in MOVED)
        or leaves(at * 4, a) and leaves(at * 4, b) and a >> 26 == b >> 26
        for at, ((a,), (b,)) in enumerate(zip(struct.iter_unpack('<I', first), struct.iter_unpack('<I', second))))


def same_functions(wanted, twin):
    """Whether a second link has the sections of the first in the same order and the same code
    in them, so that its PDB names the first one's functions section by section."""
    return [s[0] for s in wanted] == [s[0] for s in twin] and all(same_code(a[1], b[1]) for a, b in zip(wanted, twin) if a[2])


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('--set', required=True, type=Path, help='folder of the set (with build-report.json and WoaUpdate)')
    ap.add_argument('--store', required=True, type=Path, help='symbol store of read-dump.py')
    ap.add_argument('--work', required=True, type=Path, help='scratch folder; the source copy and the builds stay in it')
    ap.add_argument('--only', nargs='*', default=[], help='build folders to build (names of BUILDS in build-signed-update.py)')
    a = ap.parse_args()
    report = json.loads((a.set / 'build-report.json').read_text())
    if report.get('uncommitted_changes'):
        print('the set was built with uncommitted changes: images that differ from its commits cannot be repeated')
    work = a.work.resolve()
    top = work / f'src-{report["commit"][:8]}-{report["windows_commit"][:8]}'
    source = top / 'Mu-Silicium'
    if not source.exists():
        # Of the submodules the driver builds read two: the drivers and, in package tests, the ACPI sources.
        acpi = run('git', '-C', REPO, 'rev-parse', f'{report["commit"]}:Silicium-ACPI').stdout.strip()
        for repo, commit, target in ((REPO, report['commit'], source), (REPO / 'Windows', report['windows_commit'], source / 'Windows'),
                                     (REPO / 'Silicium-ACPI', acpi, source / 'Silicium-ACPI')):
            target.mkdir(parents=True, exist_ok=True)
            archive = subprocess.Popen(['git', '-c', 'core.fsmonitor=false', '-C', str(repo), 'archive', commit], stdout=subprocess.PIPE)
            subprocess.run(['tar', '-x', '-C', str(target)], stdin=archive.stdout, check=True)
            if archive.wait():
                sys.exit(f'git archive {commit} of {repo} failed')
        (source / 'Windows/Toolchain').symlink_to(REPO / 'Windows/Toolchain')
        for other in REPO.parent.iterdir():                 # the venv, stock binaries and references beside the repository
            if other.name != REPO.name:
                (top / other.name).symlink_to(other)
    tools, symbols, logs = work / 'bin', work / 'sym', work / 'logs'
    for folder in (tools, symbols, logs, work / 'build'):
        folder.mkdir(parents=True, exist_ok=True)
    for name, text in (('clang', COMPILER), ('clang-cl', COMPILER), ('lld-link', LINKER)):
        (tools / name).write_text(text)
        (tools / name).chmod(0o755)
    env = {**os.environ, 'PATH': f'{tools}:{os.environ["PATH"]}', 'T70_SYMBOLS': str(symbols), 'T70_SOURCE_MAP': f'{source}={REPO}'}
    builds = runpy.run_path(str(source / 'Windows/Setup/build-signed-update.py'), run_name='table')['BUILDS']
    extra = {'MtkAudio': ['--stock-acf', top / 'analysis/stock-binaries/vendor_a_firmware/aw882xx_acf.bin']}
    python = top / '.venv/bin/python'
    for folder, argv in builds.items():
        output = work / 'build' / folder
        if (a.only and folder not in a.only) or output.exists():
            continue
        locked = ['--locked'] if "'--locked'" in (source / argv[0]).read_text() else []
        result = run(python, source / argv[0], *argv[1:], *extra.get(folder, []), *locked, '--output-dir', output, env=env, cwd=source)
        log = logs / f'{folder}.log'
        log.write_text(result.stdout)
        print(f'build {folder}: ' + (f'FAILED ({result.returncode}), see {log}' if result.returncode else 'done'), flush=True)

    built = {}
    for path in (work / 'build').rglob('*'):
        if path.suffix.lower() in ('.sys', '.dll') and path.is_file():
            built.setdefault(path.name.lower(), []).append(path)
    stored = 0
    for path in sorted((a.set / 'WoaUpdate/Drivers').glob('*/*')):
        if path.suffix.lower() not in ('.sys', '.dll'):
            continue
        image, wanted = sections(path)
        line = f'{path.parent.name}/{path.name} {image.timestamp:08x}: '
        same = [p for p in built.get(path.name.lower(), []) if sections(p)[0].timestamp == image.timestamp and sections(p)[1] == wanted]
        twin = symbols / path.name
        if not same:
            others = ', '.join(f'{sections(p)[0].timestamp:08x}' for p in built.get(path.name.lower(), []))
            print(line + (f'NOT repeated, the build of these commits gives {others}' if others else 'not built here (no build makes it, or its build failed)'))
            continue
        target = a.store / path.name / image.key()
        target.mkdir(parents=True, exist_ok=True)
        if same[0].with_suffix('.map').is_file():
            shutil.copyfile(same[0].with_suffix('.map'), target / same[0].with_suffix('.map').name)
        if twin.with_suffix('.pdb').is_file() and twin.is_file() and same_functions(wanted, sections(twin)[1]):
            shutil.copyfile(twin.with_suffix('.pdb'), target / twin.with_suffix('.pdb').name)
            stored += 1
            print(line + f'repeated bit for bit; symbols in {target}')
        else:
            # Seen with MtkGpio.sys: /Z7 gives one function another length, so its PDB names other addresses.
            print(line + f'repeated bit for bit, but the build with debug information has other code: only the .map (names, no lines) in {target}')
    print(f'{stored} images have a PDB now')


if __name__ == '__main__':
    main()
