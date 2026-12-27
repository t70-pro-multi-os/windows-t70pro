#!/usr/bin/env python3
"""Sign Windows ARM64 driver packages in an isolated QEMU HVF WinPE VM on macOS."""
import argparse
import importlib.util
import os
import plistlib
import re
import shutil
import struct
import subprocess
import sys
import time
from pathlib import Path

SERVICE_FAT_MIB = 1024
SIGN_TIMEOUT_SEC = 300
BINARY_EXTS = ('.sys', '.dll')
HAL_EXT_PUBLIC = ('T70HALROOT.cer', 'T70HALEXT.cer')
HAL_EXT_FILES = (*HAL_EXT_PUBLIC, 'T70HALEXT.pfx', 'T70HALEXT.pass')


# Microsoft WinTrust.h, SPC_PE_IMAGE_PAGE_HASHES_V2_OBJID.
PAGE_HASH_OID = bytes.fromhex('06 0a 2b 06 01 04 01 82 37 02 03 02')
GRAPHICS = frozenset(('maliwddm', 'mtkvcu'))


def has_page_hashes(path: Path) -> bool:
    """Presence check for the SHA-256 page list in a signed PE. SignTool
    verifies both the Authenticode signature and the actual page values."""
    data = path.read_bytes()
    if len(data) < 64 or data[:2] != b'MZ':
        return False
    pe = int.from_bytes(data[60:64], 'little')
    if pe < 64 or pe + 24 > len(data) or data[pe:pe + 4] != b'PE\0\0':
        return False
    opt = pe + 24
    size = int.from_bytes(data[pe + 20:pe + 22], 'little')
    directory = {b'\x0b\x01': 96, b'\x0b\x02': 112}.get(data[opt:opt + 2])
    if not directory or size < directory + 40 or opt + size > len(data):
        return False
    if int.from_bytes(data[opt + directory - 4:opt + directory], 'little') < 5:
        return False
    # IMAGE_DIRECTORY_ENTRY_SECURITY is a file offset, not an RVA.
    offset, length = struct.unpack_from('<II', data, opt + directory + 32)
    if offset < opt + size or offset % 8 or length < 8 or offset + length > len(data):
        return False
    n, revision, kind = struct.unpack_from('<IHH', data, offset)
    if revision != 0x200 or kind != 2 or n < 8 or n > length:
        return False
    return PAGE_HASH_OID in data[offset + 8:offset + n]


def is_hal_extension(name):
    return name.lower().startswith('halext') and name.lower().endswith('.dll')

SIGN_CMD = r'''@echo off
setlocal EnableExtensions EnableDelayedExpansion
wpeinit.exe

set "svc="
for /l %%R in (1,1,60) do if not defined svc (
    for %%D in (C D E F G H I J K L M N O P Q R S T U V W Y Z) do if exist "%%D:\T70SIGN.TAG" set "svc=%%D:"
    if not defined svc ping.exe -n 2 127.0.0.1 >nul
)
if not defined svc goto :End

set "ROOT=%svc%\T70SIGN"
set "TOOLS=%ROOT%\Tools"
set "OUT=%ROOT%\Result"
mkdir "%OUT%" 2>nul
set "LOG=%OUT%\sign.log"
set "STATUS=%OUT%\packages.txt"
echo === T70 Pro HVF Driver Signing === > "%LOG%"
echo Service drive: %svc% >> "%LOG%"

cd /d "%ROOT%"
set /p "PASS="<"%ROOT%\T70TEST.pass"
if exist "%ROOT%\T70HALEXT.pass" set /p "HALPASS="<"%ROOT%\T70HALEXT.pass"
"%TOOLS%\import-test-cert.exe" >> "%LOG%" 2>&1
if errorlevel 1 (
    echo FAIL: import-test-cert failed with rc !errorlevel! >> "%LOG%"
    > "%OUT%\completion.txt" echo FAIL: import-test-cert
    goto :End
)
echo import-test-cert succeeded >> "%LOG%"
if exist "%ROOT%\T70HALEXT.pass" (
    pushd "%ROOT%\HALTrust"
    "%TOOLS%\import-test-cert.exe" >> "%LOG%" 2>&1
    if errorlevel 1 (
        popd
        > "%OUT%\completion.txt" echo FAIL: import HAL test trust
        goto :End
    )
    popd
)

for /d %%P in ("%ROOT%\Drivers\*") do (
    call :SignPkg "%%~fP" "%%~nxP"
    if errorlevel 1 (
        > "%OUT%\completion.txt" echo FAIL: %%~nxP
        goto :End
    )
)

> "%OUT%\completion.txt" echo COMPLETE
echo === ALL DRIVERS SIGNED AND VERIFIED === >> "%LOG%"
goto :End

:SignPkg
pushd "%~1"
echo --- Signing %~2 --- >> "%LOG%"
call sign.cmd
if errorlevel 1 (
    echo %~2 FAILED >> "%STATUS%"
    popd
    exit /b 1
)
echo %~2 SIGNED >> "%STATUS%"
popd
exit /b 0

:End
wpeutil.exe shutdown
'''


def load_make_usb(kit: Path):
    spec = importlib.util.spec_from_file_location('make_usb', kit / 'make-usb.py')
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def catalog_name(inf: Path) -> str:
    data = inf.read_bytes()
    text = data.decode('utf-16' if data[:2] in (b'\xff\xfe', b'\xfe\xff') else 'latin-1')
    m = re.search(r'(?im)^\s*CatalogFile(?:\.NT[A-Za-z0-9]*)?\s*=\s*([^\s;]+)', text)
    if not m:
        raise SystemExit(f'{inf.name}: missing CatalogFile')
    return m.group(1)


def crlf(text: str) -> bytes:
    return text.replace('\r\n', '\n').replace('\n', '\r\n').encode('ascii')


def stage_packages(drivers_in: Path, stage_drivers: Path, names: list[str]):
    for name in names:
        src = drivers_in / name
        if not src.is_dir():
            raise SystemExit(f'Missing driver directory: {src}')
        dst = stage_drivers / name
        dst.mkdir(parents=True)
        files = []
        for f in sorted(src.iterdir()):
            if not f.is_file():
                continue
            if f.suffix.lower() in ('.cat', '.cdf', '.cmd'):
                continue
            shutil.copyfile(f, dst / f.name)
            files.append(f.name)
        infs = [f for f in files if f.lower().endswith('.inf')]
        binaries = [f for f in files if f.lower().endswith(BINARY_EXTS)]
        if len(infs) != 1 or not binaries:
            raise SystemExit(f'{name}: expected 1 .inf and >=1 .sys/.dll, got {files}')
        inf = infs[0]
        cat = catalog_name(dst / inf)
        cdf = (
            '[CatalogHeader]\n'
            f'Name={cat}\n'
            'PublicVersion=0x0000001\n'
            'EncodingType=0x00010001\n'
            'CatalogVersion=2\n'
            'HashAlgorithms=SHA256\n'
            'CATATTR1=0x10010001:OSAttr:2:10.0\n'
            '[CatalogFiles]\n'
            + ''.join(f'<hash>File{i}={fn}\n' for i, fn in enumerate(files, 1))
        )
        (dst / 'package.cdf').write_bytes(crlf(cdf))
        sign_pfx = '"%TOOLS%\\signtool.exe" sign /fd SHA256 /f "%ROOT%\\T70TEST.pfx" /p "!PASS!"'
        # winload loads a HAL extension only when its own signer carries the
        # HAL Extension EKU; the catalog stays signed by the publisher.
        sign_hal = '"%TOOLS%\\signtool.exe" sign /fd SHA256 /f "%ROOT%\\T70HALEXT.pfx" /p "!HALPASS!"'
        # The protected video renderer checks individual UMD pages (CI 3002).
        # Keep catalog, HAL extension and unrelated driver policies unchanged.
        pages = ' /ph' if name.casefold() in GRAPHICS else ''
        verify_pages = ' /v /ph' if pages else ''
        hal_binaries = [b for b in binaries if is_hal_extension(b)]
        lines = []
        for b in binaries:
            lines.append(f'{sign_hal if b in hal_binaries else sign_pfx + pages} "{b}" >> "%LOG%" 2>&1')
            lines.append(f'if errorlevel 1 (echo FAIL sign {b} rc=!errorlevel! >> "%LOG%" & exit /b 1)')
        lines.append(f'"%TOOLS%\\makecat.exe" package.cdf > "%OUT%\\{name}-makecat.log" 2>&1')
        lines.append(f'if errorlevel 1 (echo FAIL makecat rc=!errorlevel! >> "%LOG%" & exit /b 1)')
        lines.append(f'if not exist "{cat}" (echo FAIL missing {cat} >> "%LOG%" & exit /b 1)')
        lines.append(f'{sign_pfx} "{cat}" >> "%LOG%" 2>&1')
        lines.append(f'if errorlevel 1 (echo FAIL sign {cat} rc=!errorlevel! >> "%LOG%" & exit /b 1)')
        # Every catalog member, data files (.bin, .json) included: a file the
        # catalog misses fails here, not at PnP install on the tablet.
        for f in files:
            lines.append(f'"%TOOLS%\\signtool.exe" verify /pa /c "{cat}" "{f}" >> "%LOG%" 2>&1')
            lines.append(f'if errorlevel 1 (echo FAIL verify {f} with {cat} rc=!errorlevel! >> "%LOG%" & exit /b 1)')
        for b in binaries:
            lines.append(f'"%TOOLS%\\signtool.exe" verify /pa{verify_pages} "{b}" >> "%LOG%" 2>&1')
            lines.append(f'if errorlevel 1 (echo FAIL verify {b} rc=!errorlevel! >> "%LOG%" & exit /b 1)')
        lines.append('exit /b 0')
        (dst / 'sign.cmd').write_bytes(crlf('\n'.join(lines) + '\n'))


def mounted_iso(iso):
    """Reuse a read-only macOS attachment of this ISO without taking ownership."""
    result = subprocess.run(["hdiutil", "info", "-plist"], capture_output=True)
    if result.returncode:
        return None
    for image in plistlib.loads(result.stdout).get("images", []):
        if image.get("image-path") != str(iso):
            continue
        for volume in image.get("system-entities", []):
            if "mount-point" not in volume:
                continue
            root = Path(volume["mount-point"])
            if (root / "sources" / "boot.wim").is_file() and os.statvfs(root).f_flag & os.ST_RDONLY:
                return root
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--iso', required=True)
    ap.add_argument('--helper-kit', required=True, help='Kit directory containing make-usb.py')
    ap.add_argument('--drivers-in', required=True, help='Directory containing driver package folders')
    ap.add_argument('--drivers', nargs='+', required=True, help='Driver folder names to sign')
    ap.add_argument('--tools', required=True, help='Directory with signtool.exe, makecat.exe, import-test-cert.exe')
    ap.add_argument('--certs', required=True, help='Directory with T70ROOT.cer, T70TEST.cer, T70TEST.pfx, T70TEST.pass')
    ap.add_argument('--work', required=True)
    ap.add_argument('--out-signed', required=True)
    a = ap.parse_args()

    iso = Path(a.iso).resolve()
    helper_kit = Path(a.helper_kit).resolve()
    drivers_in = Path(a.drivers_in).resolve()
    tools = Path(a.tools).resolve()
    certs = Path(a.certs).resolve()
    work = Path(a.work).resolve()
    out_signed = Path(a.out_signed).resolve()

    mod = load_make_usb(helper_kit)
    mod.need_tools()

    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True)
    os.chmod(work, 0o700)
    iso_mnt = work / 'iso-mnt'
    svc_mnt = work / 'svc-mnt'
    stage = work / 'stage'
    for d in (iso_mnt, svc_mnt, stage):
        d.mkdir()

    # Stage Tools, Certs, and Driver Packages
    shutil.copytree(tools, stage / 'Tools', copy_function=shutil.copyfile)
    for fn in ('T70ROOT.cer', 'T70TEST.cer', 'T70TEST.pfx', 'T70TEST.pass'):
        shutil.copyfile(certs / fn, stage / fn)
    stage_packages(drivers_in, stage / 'Drivers', a.drivers)
    with_hal = any(is_hal_extension(f.name) for f in (stage / 'Drivers').rglob('*'))
    if with_hal:
        missing = [name for name in HAL_EXT_FILES if not (certs / name).is_file()]
        if missing:
            raise SystemExit(f'HAL extension present but {missing} missing in {certs}')
        for name in HAL_EXT_FILES:
            shutil.copyfile(certs / name, stage / name)
        # Import the two public certificates inside this signing WinPE.
        # Older approved helpers use either of the two filename pairs.
        trust = stage / 'HALTrust'
        trust.mkdir()
        for name, aliases in zip(HAL_EXT_PUBLIC,
                (('WOAROOT.cer', 'T70ROOT.cer'), ('WOATEST.cer', 'T70TEST.cer'))):
            for alias in aliases:
                shutil.copyfile(certs / name, trust / alias)

    # Build WinPE service disk
    service_img = work / 'sign-service.img'
    print(f'Building WinPE signing image for {len(a.drivers)} drivers ...', flush=True)
    attached = mounted_iso(iso)
    if attached is None:
        detach_iso = mod.attach_iso(iso, iso_mnt)
    else:
        iso_mnt = attached
        detach_iso = None
    try:
        src_boot_wim = mod.find(iso_mnt, 'sources/boot.wim')
        service_wim = work / 'service.wim'
        mod.run('wimlib-imagex', 'export', src_boot_wim, '2', service_wim, '--boot', quiet=True)
        (work / 'winpeshl.ini').write_bytes(crlf(
            '[LaunchApps]\n%SYSTEMROOT%\\System32\\cmd.exe, /c %SYSTEMROOT%\\System32\\T70Sign.cmd\n'
        ))
        (work / 'T70Sign.cmd').write_bytes(crlf(SIGN_CMD))
        upd = work / 'update.txt'
        upd.write_text(
            f'add "{work / "winpeshl.ini"}" /Windows/System32/winpeshl.ini\n'
            f'add "{work / "T70Sign.cmd"}" /Windows/System32/T70Sign.cmd\n'
        )
        with open(upd) as f:
            if subprocess.run(['wimlib-imagex', 'update', str(service_wim), '1'], stdin=f, stdout=subprocess.DEVNULL).returncode:
                sys.exit('wimlib-imagex update failed')

        with open(service_img, 'wb') as f:
            f.truncate(SERVICE_FAT_MIB << 20)
        dev, detach = mod.attach_raw(service_img)
        try:
            mod.run('diskutil', 'partitionDisk', dev, '1', 'MBR', 'FAT32', 'T70SIGN', 'R', quiet=True)
            part = mod.first_partition(dev)
            mod.mac_unmount(part)
            mod.mount_fat(part, svc_mnt)
            try:
                for rel in ('efi', 'boot'):
                    shutil.copytree(mod.find(iso_mnt, rel), svc_mnt / rel, copy_function=shutil.copyfile)
                shutil.copyfile(mod.find(iso_mnt, 'bootmgr.efi'), svc_mnt / 'bootmgr.efi')
                (svc_mnt / 'sources').mkdir()
                shutil.copyfile(service_wim, svc_mnt / 'sources/boot.wim')
                (svc_mnt / 'T70SIGN.TAG').write_bytes(b'T70 Sign Service\r\n')
                shutil.copytree(stage, svc_mnt / 'T70SIGN', copy_function=shutil.copyfile)
                mod.remove_mac_housekeeping(svc_mnt)
            finally:
                mod.unmount_fat(svc_mnt)
        finally:
            detach()
        service_wim.unlink()
    finally:
        if detach_iso is not None:
            detach_iso()

    # Boot QEMU HVF WinPE (no network)
    code, template = mod.find_firmware()
    vars_fd = work / 'vars.fd'
    if template:
        shutil.copyfile(template, vars_fd)
    else:
        with open(vars_fd, 'wb') as f:
            f.truncate(code.stat().st_size)

    cmd = [
        mod.QEMU,
        '-M', 'virt,gic-version=3,acpi=on',
        '-accel', 'hvf', '-cpu', 'host',
        '-m', '2048', '-smp', '4',
        '-nodefaults', '-nic', 'none', '-display', 'none',
        '-device', 'ramfb',
        '-device', 'qemu-xhci', '-device', 'usb-kbd',
        '-drive', f'if=pflash,unit=0,format=raw,readonly=on,file={code}',
        '-drive', f'if=pflash,unit=1,format=raw,file={vars_fd}',
        '-drive', f'if=none,format=raw,id=svc,file={service_img}',
        '-device', 'nvme,drive=svc,serial=T70SIGN,bootindex=1',
        '-serial', f'file:{work / "serial.log"}',
        '-monitor', 'none', '-no-reboot',
    ]
    print('Launching QEMU HVF signing VM ...', flush=True)
    t0 = time.monotonic()
    with open(work / 'qemu.log', 'w') as qlog:
        proc = subprocess.Popen(cmd, stdout=qlog, stderr=subprocess.STDOUT)
        try:
            proc.wait(timeout=SIGN_TIMEOUT_SEC)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
            sys.exit(f'Signing VM timed out after {SIGN_TIMEOUT_SEC}s')
    print(f'QEMU HVF exited rc={proc.returncode} in {time.monotonic() - t0:.1f}s', flush=True)

    # Collect signed packages & logs
    result_dir = work / 'result'
    if out_signed.exists():
        shutil.rmtree(out_signed)
    out_signed.mkdir(parents=True)

    dev, detach = mod.attach_raw(service_img)
    try:
        part = None
        for _ in range(50):
            part = mod.first_partition(dev)
            if part and os.path.exists(part):
                break
            time.sleep(0.2)
        mod.mount_fat(part, svc_mnt, readonly=True)
        try:
            res = svc_mnt / 'T70SIGN/Result'
            if res.is_dir():
                shutil.copytree(res, result_dir, copy_function=shutil.copyfile, dirs_exist_ok=True)
            comp = (result_dir / 'completion.txt').read_text(errors='replace').strip() if (result_dir / 'completion.txt').is_file() else ''
            print(f'Signing completion: {comp!r}', flush=True)
            if (result_dir / 'packages.txt').is_file():
                print((result_dir / 'packages.txt').read_text(errors='replace').strip(), flush=True)
            if comp != 'COMPLETE':
                if (result_dir / 'sign.log').is_file():
                    print((result_dir / 'sign.log').read_text(errors='replace')[-4000:], flush=True)
                sys.exit(f'Signing failed: {comp!r}')

            for name in a.drivers:
                pkg_src = svc_mnt / 'T70SIGN/Drivers' / name
                pkg_dst = out_signed / name
                pkg_dst.mkdir()
                for f in sorted(pkg_src.iterdir()):
                    if f.is_file() and f.suffix.lower() not in ('.cdf', '.cmd'):
                        shutil.copyfile(f, pkg_dst / f.name)
                if not list(pkg_dst.glob('*.cat')):
                    sys.exit(f'Missing generated .cat for {name}')
            shutil.copyfile(certs / 'T70ROOT.cer', out_signed / 'T70Pro-Setup-Test-CA.cer')
            shutil.copyfile(certs / 'T70TEST.cer', out_signed / 'T70Pro-Setup-Test-Publisher.cer')
            if with_hal:
                for name in HAL_EXT_PUBLIC:
                    shutil.copyfile(certs / name, out_signed / name)
        finally:
            mod.unmount_fat(svc_mnt)
    finally:
        detach()

    # Remove service image containing PFX/pass immediately
    service_img.unlink()
    shutil.rmtree(stage)
    for name in a.drivers:
        if name.casefold() in GRAPHICS:
            for binary in (out_signed / name).iterdir():
                if binary.suffix.lower() in BINARY_EXTS and not has_page_hashes(binary):
                    sys.exit(f'Missing SHA-256 page hashes: {name}/{binary.name}')
    print(f'SIGNED_DRIVERS_READY: {out_signed} ({len(a.drivers)} packages)', flush=True)


if __name__ == '__main__':
    main()
