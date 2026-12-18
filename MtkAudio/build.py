#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the ARM64 MtkAudio driver with Windows/Toolchain and stage its package.

Compiles every production .c/.cpp in this directory with clang-cl /W4 /WX
against the pinned WDK/SDK 10.0.26100 and KMDF 1.33 headers that
Windows/prepare-toolchain.py acquires, links MtkAudio.sys with lld-link
(/driver:wdm, /subsystem:native, entry FxDriverEntry) against the PortCls,
KMDF 1.33 and kernel import libraries the objects actually use, verifies the
PE, its imports and the KMDF version against MtkAudio.inf, writes report.json,
then stages OUTPUT/package with stage-audio-package.py: MtkAudio.inf and
MtkAudio.sys, plus aw882xx_acf.bin only when --stock-acf supplies the
identified stock file. Unsigned: no catalog, signature or installation.
Runs on the Linux builder under the shared build lock.
"""
from pathlib import Path
import argparse
import hashlib
import importlib.util
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile

KMDF_MINOR = 33
KMDF_VERSION = f'1.{KMDF_MINOR}'
SDK = '10.0.26100.0'
# Import libraries the sources may need; each one must supply a symbol.
KM_LIBRARIES = ('portcls.lib', 'ntoskrnl.lib', 'hal.lib', 'volatileaccessk.lib',
                'bufferoverflowfastfailk.lib')
KMDF_LIBRARIES = ('wdfdriverentry.lib', 'wdfldr.lib')
ALLOWED_DLLS = {'ntoskrnl.exe', 'hal.dll', 'portcls.sys', 'wdfldr.sys'}
REQUIRED_IMPORTS = {'wdfldr.sys': {'WdfVersionBind', 'WdfVersionUnbind'},
                    'portcls.sys': {'PcInitializeAdapterDriver', 'PcAddAdapterDevice',
                                    'PcDispatchIrp', 'PcNewPort', 'PcRegisterSubdevice'}}


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def need(ok, message):
    if not ok:
        raise SystemExit('MtkAudio build: ' + message)


def run(command, log):
    result = subprocess.run([str(x) for x in command], stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True)
    log.write_text(result.stdout)
    return result


def symbols(path, undefined):
    out = subprocess.run(['llvm-nm', '--format=posix', '--extern-only',
                          '--undefined-only' if undefined else '--defined-only', str(path)],
                         capture_output=True, text=True, check=True).stdout
    # Archive member headings have no one-letter symbol type column.
    return {p[0] for line in out.splitlines() if len(p := line.split()) >= 2 and len(p[1]) == 1}


def verify_pe(image, link_map):
    """Same checks as MtkBtif/build.py plus PE32+/native/WDM details."""
    data = image.read_bytes()
    need(data[:2] == b'MZ', 'not a PE image')
    pe = struct.unpack_from('<I', data, 0x3c)[0]
    need(data[pe:pe+4] == b'PE\0\0' and struct.unpack_from('<H', data, pe+4)[0] == 0xaa64, 'not ARM64')
    opt = pe + 24
    need(struct.unpack_from('<H', data, opt)[0] == 0x20b, 'not PE32+')
    need(struct.unpack_from('<H', data, opt+68)[0] == 1, 'not a native-subsystem image')
    characteristics = struct.unpack_from('<H', data, opt+70)[0]
    need(characteristics & 0x2000, 'WDM driver flag missing')
    need(not characteristics & 0x8000, 'Terminal Server aware flag must be clear')
    checksum = struct.unpack_from('<I', data, opt+64)[0]
    total = 0
    for pos in range(0, len(data), 2):
        if opt+64 <= pos < opt+68:
            continue
        total += int.from_bytes(data[pos:pos+2], 'little')
        total = (total & 0xffff) + (total >> 16)
    total = (total & 0xffff) + (total >> 16)
    need(checksum and checksum == (total & 0xffff) + len(data), 'PE checksum mismatch')
    need(struct.unpack_from('<I', data, opt+144)[0] == 0, 'unexpected certificate directory')
    found = {name: int(address, 16) for name, address in re.findall(
        r'^\s*[0-9a-fA-F]{4}:[0-9a-fA-F]{8}\s+(\S+)\s+([0-9a-fA-F]{16})\s+', link_map.read_text(), re.M)}
    base = struct.unpack_from('<Q', data, opt+24)[0]
    entry = base + struct.unpack_from('<I', data, opt+16)[0]
    need(found.get('FxDriverEntry') == entry and 'DriverEntry' in found and found['DriverEntry'] != entry,
         'KMDF framework entry (FxDriverEntry -> DriverEntry) not linked')
    return {'machine': 'ARM64', 'format': 'PE32+', 'subsystem': 'native', 'wdm_driver': True,
            'terminal_server_aware': False, 'checksum': checksum, 'entry': 'FxDriverEntry',
            'bytes': len(data), 'sha256': hashlib.sha256(data).hexdigest(), 'signed': False}


def parse_imports(text):
    imports, current = {}, None
    for line in text.splitlines():
        line = line.strip()
        if m := re.match(r'Name:\s*(\S+)$', line):
            current = m[1].lower()
            imports.setdefault(current, [])
        elif current and (m := re.match(r'Symbol:\s*(\S+)', line)):
            imports[current].append(m[1])
    return {name: sorted(funcs) for name, funcs in sorted(imports.items())}


def inf_kmdf_version(inf):
    values = re.findall(r'^\s*KmdfLibraryVersion\s*=\s*(\S+)\s*$', inf, re.M | re.I)
    need(len(values) == 1, 'MtkAudio.inf must declare exactly one KmdfLibraryVersion')
    return values[0]


def inf_driver_build(inf):
    """MTK_AUDIO_DRIVER_BUILD: DriverVer a.b.c.d as one byte per field."""
    values = re.findall(r'^\s*DriverVer\s*=\s*[^,\s]+\s*,\s*(\d+)\.(\d+)\.(\d+)\.(\d+)\s*$', inf, re.M | re.I)
    need(len(values) == 1, 'MtkAudio.inf must declare exactly one DriverVer a.b.c.d')
    fields = [int(x) for x in values[0]]
    need(all(x < 256 for x in fields) and any(fields), 'DriverVer fields must each fit one byte')
    return f'{(fields[0] << 24) | (fields[1] << 16) | (fields[2] << 8) | fields[3]:#010x}u'


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--output-dir', type=Path, required=True,
                        help='new artifact directory (relative paths: repository root); keep it under a '
                             'git-ignored Build directory')
    parser.add_argument('--stock-acf', type=Path,
                        help='optional extracted stock aw882xx_acf.bin to stage (SHA256 checked)')
    parser.add_argument('--locked', action='store_true', help=argparse.SUPPRESS)
    args = parser.parse_args()
    here = Path(__file__).resolve().parent
    root = here.parents[1]
    out = args.output_dir.expanduser()
    out = (out if out.is_absolute() else root / out).resolve()
    if out.exists():
        parser.error('output directory must not already exist')
    if not out.parent.is_dir():
        parser.error('output parent directory must already exist')
    acf = args.stock_acf.expanduser().resolve() if args.stock_acf else None
    if acf and not acf.is_file():
        parser.error('--stock-acf file not found')
    if sys.platform != 'linux':
        parser.error('run on the Linux builder (clang-cl, lld-link, llvm-readobj, llvm-nm)')
    missing = [tool for tool in ('clang-cl', 'lld-link', 'llvm-readobj', 'llvm-nm') if not shutil.which(tool)]
    if missing:
        parser.error('missing tools: ' + ', '.join(missing))
    if not args.locked:
        os.execv(root / 'Resources/Scripts/with-build-lock', [
            str(root / 'Resources/Scripts/with-build-lock'), 'MT6789',
            'Link MtkAudio PortCls driver', '--', sys.executable,
            str(Path(__file__).resolve()), '--locked', *sys.argv[1:]])

    toolchain = root / 'Windows/Toolchain'
    wdk = toolchain / 'microsoft.windows.wdk.arm64/c'
    sdk = toolchain / 'microsoft.windows.sdk.cpp/c'
    crt = next((toolchain / 'msvc-crt-headers').rglob('excpt.h')).parent
    includes = [wdk/'Include'/SDK/'km', wdk/'Include'/SDK/'km/crt', wdk/'Include'/SDK/'shared',
                sdk/'Include'/SDK/'shared', sdk/'Include'/SDK/'ucrt', crt,
                wdk/'Include/wdf/kmdf'/KMDF_VERSION, wdk/'Include'/SDK/'km/spb/1.1']
    km = wdk/'Lib'/SDK/'km/ARM64'
    kmdf = wdk/'Lib/wdf/kmdf/ARM64'/KMDF_VERSION
    libraries = [kmdf/x for x in KMDF_LIBRARIES] + [km/x for x in KM_LIBRARIES]
    for path in includes + libraries:
        need(path.exists(), f'pinned toolchain input missing: {path} (run Windows/prepare-toolchain.py)')
    stage_spec = importlib.util.spec_from_file_location('stage_audio_package', here / 'stage-audio-package.py')
    stage_module = importlib.util.module_from_spec(stage_spec)
    stage_spec.loader.exec_module(stage_module)
    sources = stage_module.production_sources(here)
    silicon_include = root / 'Silicon/MediaTek/MediaTekPkg/Include'
    shared_headers = stage_module.shared_headers(here)
    headers = stage_module.project_headers(here)
    inf_path = here / 'MtkAudio.inf'
    inputs = [*sources, *headers, inf_path, Path(__file__).resolve(), here/'stage-audio-package.py',
              here/'check-kmdf-minimum.py', toolchain/'manifest.json', *libraries]
    before = {str(p.relative_to(root)): sha(p) for p in inputs}
    inf_version = inf_kmdf_version(inf_path.read_text(encoding='utf-8'))
    need(inf_version == KMDF_VERSION, f'MtkAudio.inf KmdfLibraryVersion={inf_version}, linked {KMDF_VERSION}')

    with tempfile.TemporaryDirectory(prefix='.mtkaudio-build-', dir=out.parent) as tmp:
        stage = Path(tmp)
        # Case-insensitive view of Microsoft's headers, as Windows/build.py does.
        roots = [{'type': 'directory', 'name': str(folder), 'contents': [
                  {'type': 'file', 'name': str(p.relative_to(folder)), 'external-contents': str(p)}
                  for p in folder.rglob('*') if p.is_file()]} for folder in includes]
        overlay = stage / 'wdk-overlay.json'
        overlay.write_text(json.dumps({'version': 0, 'case-sensitive': False, 'roots': roots}))
        flags = ['clang-cl', '--target=arm64-pc-windows-msvc', '/nologo', '/c', '/kernel', '/O2', '/GS', '/Zl',
                 '/W4', '/WX', '/D_ARM64_', '/DWIN64', '/DWINVER=0x0A00', '/D_WIN32_WINNT=0x0A00',
                 '/DNTDDI_VERSION=0x0A000010',
                 # Exact KMDF contract: 1.33 headers/libraries, 1.33 runtime minimum.
                 '/DKMDF_VERSION_MAJOR=1', f'/DKMDF_VERSION_MINOR={KMDF_MINOR}',
                 f'/DKMDF_MINIMUM_VERSION_REQUIRED={KMDF_MINOR}',
                 # Attempt markers name the build that left them (AudioAttempt.h).
                 '/DMTK_AUDIO_DRIVER_BUILD=' + inf_driver_build(inf_path.read_text(encoding='utf-8')),
                 # WDK relies on MSVC accepting invalid ## token pastes and intrinsic annotations.
                 '/clang:-Wno-invalid-token-paste', '/clang:-Wno-nonportable-include-path',
                 '/clang:-Wno-ignored-attributes', '/clang:-Werror=incompatible-pointer-types',
                 '/clang:-ivfsoverlay', '/clang:' + str(overlay), '/showIncludes', '/I' + str(silicon_include)]
        flags += ['/imsvc' + str(p) for p in includes]
        # Compiler builtin headers (stdint.h, intrin.h, ...) are the only other include root.
        resource = Path(subprocess.check_output(['clang-cl', '/clang:-print-resource-dir'], text=True).strip()).resolve()
        trusted_include_roots = tuple(folder.resolve() for folder in includes)
        components, objects, failed = [], [], []
        for source in sources:
            obj = stage / (source.stem + '.obj')
            language = ['/TP', '/std:c++17', '/GR-', '/EHs-c-'] if source.suffix == '.cpp' else ['/TC']
            command = flags + language + ['/Fo' + str(obj), str(source)]
            result = run(command, stage / (source.stem + '.log'))
            included = [Path(m.strip()).resolve() for m in
                        re.findall(r'^Note: including file:\s*(.+)$', result.stdout, re.M)]
            foreign = sorted({str(p) for p in included if p.parent != here and p not in shared_headers and
                              not any(folder in p.parents for folder in trusted_include_roots) and
                              resource not in p.parents})
            warnings = len(re.findall(r'\bwarning:', result.stdout))
            components.append({'source': source.name, 'source_sha256': sha(source),
                               'command': command, 'exit': result.returncode,
                               'warnings': warnings, 'foreign_includes': foreign})
            if result.returncode or warnings or foreign or not obj.is_file() or obj.read_bytes()[:2] != b'\x64\xaa':
                failed.append(source.name)
                print('\n'.join([l for l in result.stdout.splitlines()
                                 if 'error' in l or 'warning:' in l][:20] + foreign), file=sys.stderr)
            objects.append(obj)
        need(not failed, 'compile failed: ' + ', '.join(failed))
        defined = set().union(*(symbols(x, False) for x in objects))
        undefined = set().union(*(symbols(x, True) for x in objects)) - defined
        providers = {}
        for library in libraries:
            providers[library.name] = sorted(undefined & symbols(library, False))
        unresolved = sorted(undefined - set().union(*map(set, providers.values())))
        project = sorted(x for x in undefined if x.removeprefix('__imp_').startswith(('Mtk', 'MTK', 'Aw', 'AW')))
        need(not project, 'unresolved project symbols: ' + ', '.join(project))
        need(not unresolved, 'symbols without an import library: ' + ', '.join(unresolved))
        # wdfldr.lib serves wdfdriverentry.lib's FxDriverEntry (WdfVersionBind/
        # Unbind), not the objects; the import check below proves its use.
        unused = [name for name, provided in providers.items() if not provided and name != 'wdfldr.lib']
        need(not unused, 'import libraries supplying nothing: ' + ', '.join(unused))
        image, link_map = stage / 'MtkAudio.sys', stage / 'MtkAudio.map'
        # The Windows loader rejects native kernel images with LLD's default TSAWARE flag.
        link = ['lld-link', '/nologo', '/driver:wdm', '/release', '/machine:arm64', '/subsystem:native,10.00',
                '/entry:FxDriverEntry', '/nodefaultlib', '/dynamicbase', '/nxcompat', '/tsaware:no',
                '/osversion:10.0', '/Brepro', '/out:' + str(image), '/map:' + str(link_map),
                *map(str, objects), *map(str, libraries)]
        result = run(link, stage / 'link.log')
        if result.returncode:
            print(result.stdout[-4000:], file=sys.stderr)
        need(result.returncode == 0, 'link failed')
        pe = verify_pe(image, link_map)
        readobj = subprocess.check_output(['llvm-readobj', '--file-headers', '--coff-imports', str(image)], text=True)
        need('IMAGE_FILE_MACHINE_ARM64' in readobj and 'IMAGE_SUBSYSTEM_NATIVE' in readobj, 'readobj header check')
        imports = parse_imports(readobj)
        need(set(imports) <= ALLOWED_DLLS, 'unexpected imported modules: ' + ', '.join(sorted(set(imports) - ALLOWED_DLLS)))
        for dll, names in REQUIRED_IMPORTS.items():
            need(names <= set(imports.get(dll, [])), f'{dll} imports missing: ' + ', '.join(sorted(names - set(imports.get(dll, [])))))
        minimum = json.loads(subprocess.check_output(
            [sys.executable, str(here / 'check-kmdf-minimum.py'), str(stage), '--pe', str(image),
             '--map', str(link_map), '--expected', str(KMDF_MINOR)], text=True))
        need(minimum.get('linked_minimum', {}).get('value') == KMDF_MINOR, 'linked KMDF minimum')
        after = {str(p.relative_to(root)): sha(p) for p in inputs}
        need(before == after, 'build inputs changed during the build')
        report = {
            'state': 'cross-compiled and linked, unsigned; not installed, loaded or hardware-tested',
            'tool': 'Windows/MtkAudio/build.py',
            'compiler': subprocess.check_output(['clang-cl', '--version'], text=True).splitlines()[0],
            'linker': subprocess.check_output(['lld-link', '--version'], text=True).strip(),
            'toolchain': json.loads((toolchain / 'manifest.json').read_text()),
            'kmdf': {'headers': KMDF_VERSION, 'libraries': KMDF_VERSION, 'KMDF_VERSION_MINOR': KMDF_MINOR,
                     'KMDF_MINIMUM_VERSION_REQUIRED': KMDF_MINOR, 'inf_KmdfLibraryVersion': inf_version},
            'components': components,
            'project_headers_sha256': {p.name: sha(p) for p in headers},
            'external_symbols': sorted(undefined), 'unresolved_project_symbols': [],
            'libraries_sha256': {str(p.relative_to(root)): sha(p) for p in libraries},
            'library_providers': providers,
            'audit_completed': True, 'driver_link_succeeded': True,
            'link': {'command': link, 'exit': 0, 'diagnostics': result.stdout},
            'driver_image': str(out / 'MtkAudio.sys'), 'driver_sha256': pe['sha256'],
            'pe': pe, 'imports': imports, 'kmdf_binary_minimum': minimum,
            'inputs_sha256': after,
        }
        (stage / 'report.json').write_text(json.dumps(report, indent=2) + '\n')
        out.mkdir()
        for name in ('MtkAudio.sys', 'MtkAudio.map', 'report.json', 'link.log'):
            shutil.copyfile(stage / name, out / name)
    stage_command = [sys.executable, str(here / 'stage-audio-package.py'), '--report', str(out / 'report.json'),
                     '--output', str(out / 'package'), *(['--stock-acf', str(acf)] if acf else [])]
    staged = subprocess.run(stage_command, capture_output=True, text=True)
    sys.stdout.write(staged.stdout)
    need(staged.returncode == 0, 'staging failed (see output above)')
    print(f'MtkAudio.sys linked ({pe["bytes"]} bytes, KMDF {KMDF_VERSION}); package: {out / "package"}')


if __name__ == '__main__':
    main()
