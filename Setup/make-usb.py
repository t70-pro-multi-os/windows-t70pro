#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Make an MT6789 Windows install stick from the official Windows ARM64 ISO.

macOS and Linux. (Windows: make-usb.cmd.)

    sudo python3 make-usb.py --iso Win11_arm64.iso --disk /dev/sdX     (Linux, as root)
    python3 make-usb.py --iso Win11_arm64.iso --disk /dev/disk4        (macOS)

It needs wimlib and QEMU (brew install wimlib qemu / apt install wimtools
qemu-system-arm qemu-efi-aarch64) and, on Linux, dosfstools. The whole stick
is erased. The ISO is used as it is; the only changes are, all on the stick:

  - one FAT32 partition holding the ISO's files;
  - sources\\install.wim split into install*.swm (FAT32 files stop at 4 GiB);
  - the tablet drivers added to sources\\boot.wim (Setup image) with DISM, so
    Plug and Play starts them as Windows PE boots, and \\WOA with
    winpeshl.ini, which run Setup and get the new Windows ready for the test
    signed drivers. macOS and Linux have no DISM: it runs in a virtual
    machine started from a copy of that same Setup image;
  - test signing switched on for the Setup entry of efi\\microsoft\\boot\\bcd.

Everything written is read back and compared before the stick is ejected.
"""
import argparse
import hashlib
import json
import os
import plistlib
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.dont_write_bytecode = True      # leave the kit folder as it was
sys.path.insert(0, str(HERE))
import reghive  # noqa: E402

LABEL = 'WOAWIN'
QEMU = 'qemu-system-aarch64'
SPLIT_MIB = 3800
FAT32_MAX = 4 * 1024 ** 3 - 1


def die(msg):
    sys.exit(f'make-usb: {msg}')


def run(*cmd, capture=False, check=True, quiet=False):
    if not quiet:
        print('  $', ' '.join(str(c) for c in cmd), flush=True)
    r = subprocess.run([str(c) for c in cmd], text=True,
                       stdout=subprocess.PIPE if capture else None,
                       stderr=subprocess.PIPE if capture else None)
    if check and r.returncode:
        die(f'{cmd[0]} failed ({r.returncode})' + (f': {r.stderr.strip()}' if capture else ''))
    return r


def sha256(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for chunk in iter(lambda: f.read(1 << 22), b''):
            h.update(chunk)
    return h.hexdigest()


def check_kit():
    payload = HERE / 'payload'
    sums = HERE / 'SHA256SUMS.txt'
    if not payload.is_dir() or not sums.is_file():
        die('payload/ or SHA256SUMS.txt missing next to this script; use the kit made by make-kit.py')
    bad = []
    for line in sums.read_text().splitlines():
        if not line.strip():
            continue
        digest, name = line.split(None, 1)
        name = name.lstrip('*')
        p = HERE / name
        if not p.is_file() or sha256(p) != digest:
            bad.append(name)
    if bad:
        die('kit files differ from SHA256SUMS.txt: ' + ', '.join(bad[:5]))
    for need in ('WoaSetup.cmd', 'winpeshl.ini', 'ServiceSetupImage.cmd', 'trust-os.reg', 'winpe.txt', 'driver-versions.txt'):
        if not (payload / need).is_file():
            die(f'payload/{need} missing')
    return payload


def need_tools():
    tools = ['wimlib-imagex', QEMU]
    tools += ['diskutil', 'hdiutil'] if sys.platform == 'darwin' else ['sfdisk', 'mkfs.vfat', 'mount', 'umount', 'lsblk', 'blockdev', 'losetup']
    missing = [t for t in tools if shutil.which(t) is None]
    hint = ('brew install wimlib qemu' if sys.platform == 'darwin' else
            'apt install wimtools qemu-system-arm qemu-efi-aarch64 dosfstools (or your distribution\'s packages)')
    if missing:
        die('missing tools: ' + ', '.join(missing) + f' ({hint})')
    if find_firmware() is None:
        die(f'no UEFI firmware for 64-bit ARM virtual machines found ({hint})')


# ---- the target disk ------------------------------------------------------
def linux_disk(dev):
    rows = json.loads(run('lsblk', '-J', '--list', '-b', '-o', 'NAME,PATH,TYPE,SIZE,RM,TRAN,MODEL,MOUNTPOINTS', dev,
                          capture=True, quiet=True).stdout)['blockdevices']
    disk = [r for r in rows if r['path'] == os.path.realpath(dev)]
    if len(disk) != 1:
        die(f'{dev} not found')
    info = disk[0]
    if info['type'] not in ('disk', 'loop'):
        die(f'{dev} is a {info["type"]}, not a whole disk')
    usb = info['type'] == 'loop' or info.get('tran') == 'usb' or info.get('rm') in (True, '1', 1)
    if not usb:
        die(f'{dev} is not a USB or removable disk; refusing to erase it')
    mounts = [m for r in rows for m in (r.get('mountpoints') or []) if m]
    if any(m in ('/', '/boot', '/boot/efi', '/usr', '/home') for m in mounts):
        die(f'{dev} holds a system mount ({mounts}); refusing')
    return dict(size=int(info['size']), name=f"{info.get('model') or info['type']} {dev}", mounts=mounts)


def mac_disk(dev):
    r = run('diskutil', 'info', '-plist', dev, capture=True, quiet=True)
    info = plistlib.loads(r.stdout.encode())
    if not info.get('WholeDisk'):
        die(f'{dev} is not a whole disk')
    proto = info.get('BusProtocol', '')
    if info.get('Internal') and proto != 'Disk Image':
        die(f'{dev} is an internal disk; refusing to erase it')
    if proto not in ('USB', 'Disk Image') and not info.get('Removable') and not info.get('RemovableMedia'):
        die(f'{dev} ({proto}) is not a USB or removable disk; refusing to erase it')
    boot = plistlib.loads(run('diskutil', 'info', '-plist', '/', capture=True, quiet=True).stdout.encode())
    if boot.get('ParentWholeDisk') == info.get('DeviceIdentifier'):
        die(f'{dev} holds the running system; refusing')
    return dict(size=int(info['TotalSize']), name=f"{info.get('MediaName', '')} {dev} ({proto})", mounts=[])


def mac_unmount(target, verb='unmount'):
    """diskutil unmount (or unmountDisk), retried: Spotlight (mdsync) can hold a
    volume that was just created or mounted for a few seconds and dissent."""
    for _ in range(10):
        if run('diskutil', verb, target, check=False, quiet=True).returncode == 0:
            print('  $ diskutil', verb, target, flush=True)
            return
        time.sleep(1)
    run('diskutil', verb, 'force', target)


def format_disk(dev, mnt):
    """Erase dev to one MBR FAT32 partition labelled WOAWIN, mounted at mnt."""
    if sys.platform == 'darwin':
        mac_unmount(dev, 'unmountDisk')
        run('diskutil', 'eraseDisk', 'FAT32', LABEL, 'MBRFormat', dev)
        part = plistlib.loads(run('diskutil', 'list', '-plist', dev, capture=True, quiet=True).stdout.encode())
        parts = part['AllDisksAndPartitions'][0].get('Partitions', [])
        if len(parts) != 1:
            die(f'expected one partition on {dev} after erasing, found {len(parts)}')
        pdev = '/dev/' + parts[0]['DeviceIdentifier']
        # eraseDisk mounts the new volume under /Volumes, where Spotlight
        # starts indexing it; work on a nobrowse mount it leaves alone.
        mac_unmount(pdev)
        run('diskutil', 'mount', 'nobrowse', '-mountPoint', mnt, pdev)
        remove_mac_housekeeping(mnt)
        return pdev
    for m in linux_disk(dev)['mounts']:
        run('umount', m)
    if shutil.which('wipefs'):
        run('wipefs', '-a', dev)
    r = subprocess.run(['sfdisk', '--quiet', dev], input='label: dos\n,,c,*\n', text=True)
    if r.returncode:
        die('sfdisk failed')
    run('blockdev', '--rereadpt', dev, check=False)
    if shutil.which('udevadm'):
        run('udevadm', 'settle', check=False)
    pdev = None
    for _ in range(50):
        rows = json.loads(run('lsblk', '-J', '--list', '-o', 'PATH,TYPE', dev, capture=True, quiet=True).stdout)
        parts = [r['path'] for r in rows['blockdevices'] if r['type'] == 'part']
        if len(parts) == 1 and os.path.exists(parts[0]):
            pdev = parts[0]
            break
        time.sleep(0.2)
    if pdev is None:
        die(f'the new partition on {dev} did not appear')
    run('mkfs.vfat', '-F', '32', '-n', LABEL, pdev)
    run('mount', '-t', 'vfat', '-o', 'utf8,flush', pdev, mnt)
    return pdev


def unmount(mnt, dev):
    if sys.platform == 'darwin':
        mac_unmount(mnt)
    else:
        run('sync')
        run('umount', mnt)
        run('blockdev', '--flushbufs', dev, check=False)


def remount(pdev, mnt):
    if sys.platform == 'darwin':
        run('diskutil', 'mount', 'readOnly', 'nobrowse', '-mountPoint', mnt, pdev)
    else:
        # The unmount just before sends udev a change event; its probe can
        # hold the partition for a moment ("already mounted or busy").
        if shutil.which('udevadm'):
            run('udevadm', 'settle', check=False)
        for attempt in range(10):
            if run('mount', '-t', 'vfat', '-o', 'ro,utf8', pdev, mnt, check=attempt == 9).returncode == 0:
                break
            time.sleep(0.5)


# ---- the ISO --------------------------------------------------------------
def attach_iso(iso, mnt):
    if sys.platform == 'darwin':
        out = run('hdiutil', 'attach', '-readonly', '-nobrowse', '-noverify', '-plist',
                  '-mountpoint', mnt, iso, capture=True).stdout
        devs = [e['dev-entry'] for e in plistlib.loads(out.encode())['system-entities'] if 'dev-entry' in e]
        return lambda: run('hdiutil', 'detach', devs[0] if devs else mnt, check=False)
    run('mount', '-o', 'loop,ro', iso, mnt)
    return lambda: run('umount', mnt, check=False)


def find(root, rel):
    """Case-insensitive lookup of rel (a/b/c) under root."""
    p = Path(root)
    for part in rel.split('/'):
        hits = [c for c in p.iterdir() if c.name.lower() == part.lower()] if p.is_dir() else []
        if len(hits) != 1:
            return None
        p = hits[0]
    return p


def check_iso(src):
    for rel in ('sources/setup.exe', 'sources/boot.wim', 'efi/microsoft/boot/bcd', 'efi/boot/bootaa64.efi'):
        if find(src, rel) is None:
            die(f'the ISO has no {rel}; is it the Windows 11 ARM64 ISO?')
    image = find(src, 'sources/install.wim') or find(src, 'sources/install.esd')
    if image is None:
        die('the ISO has no sources/install.wim or install.esd')
    info = run('wimlib-imagex', 'info', find(src, 'sources/boot.wim'), '2', capture=True, quiet=True).stdout
    fields = dict(l.split(':', 1) for l in info.splitlines() if ':' in l)
    if fields.get('Architecture', '').strip() != 'ARM64':
        die('boot.wim image 2 is not ARM64; use the Windows 11 ARM64 ISO')
    if 'Setup' not in fields.get('Name', ''):
        die('boot.wim image 2 is not Windows Setup')
    if image.suffix.lower() == '.esd' and image.stat().st_size > FAT32_MAX:
        die('install.esd is larger than 4 GiB; this script splits only install.wim')
    return image, fields


# ---- the stick ------------------------------------------------------------
def copy_tree(src, dst, skip):
    copied = []
    for root, dirs, files in os.walk(src):
        rel = Path(root).relative_to(src)
        (dst / rel).mkdir(parents=True, exist_ok=True)
        for f in files:
            r = (rel / f)
            if r.as_posix().lower() in skip:
                continue
            shutil.copyfile(Path(root) / f, dst / r)
            copied.append(r)
    return copied


MAC_HOUSEKEEPING = ('.Spotlight-V100', '.fseventsd', '.Trashes', '.TemporaryItems')


def remove_mac_housekeeping(mnt):
    """macOS writes ._name files beside files and folders on FAT volumes, and
    Spotlight and fseventsd keep folders at the root of volumes they watch."""
    for name in MAC_HOUSEKEEPING:
        p = Path(mnt) / name
        if p.is_dir() and not p.is_symlink():
            shutil.rmtree(p)
        elif p.exists():
            p.unlink()
    for root, dirs, files in os.walk(mnt):
        for f in files:
            if f.startswith('._') and (Path(root) / f[2:]).exists():
                (Path(root) / f).unlink()


# ---- the Setup image: DISM in the ISO's own Windows PE --------------------
# DISM adds drivers to a Windows image; macOS and Linux have none. The Setup
# image (image 2 of the ISO's boot.wim) is Windows PE with DISM, the very
# build it services. A copy of it starts in a QEMU virtual machine
# (64-bit ARM, UEFI) from one disk: a FAT32 partition with the ISO's boot
# files, that copy as sources\boot.wim, and the work (WOASVC.TAG, WOASVC\:
# the boot.wim to change, the kit's payload), then free space that Windows PE
# formats NTFS for DISM to mount the image on. (Image 1, the plain Windows
# PE, mounts the image but cannot add drivers: DISM's image session host fails
# there with 0x80004002.) ServiceSetupImage.cmd does the
# servicing, the same script make-usb.ps1 runs on Windows; the virtual
# machine has no network and is gone when it powers off.
SERVICE_FAT = 4 << 30
SERVICE_DISK = 16 << 30
SERVICE_MINUTES = 120
# The image the virtual machine starts: Windows Setup's own Windows PE.
SERVICE_IMAGE = '2'

SERVICE_START = r'''@echo off
rem MT6789 Setup image servicing (virtual machine only, made by make-usb.py).
wpeinit.exe
set "svc="
for /l %%R in (1,1,60) do if not defined svc (
    for %%D in (C D E F G H I J K L M N O P Q R S T U V W Y Z) do if exist "%%D:\WOASVC.TAG" set "svc=%%D:"
    if not defined svc ping.exe -n 2 127.0.0.1 >nul
)
if not defined svc goto :End
mkdir "%svc%\WOASVC\Result" 2>nul
rem The only disk: its free space becomes the NTFS volume W: for DISM.
> X:\woadp.txt echo select disk 0
>>X:\woadp.txt echo create partition primary
>>X:\woadp.txt echo format fs=ntfs quick label=WOAWORK
>>X:\woadp.txt echo assign letter=W
diskpart.exe /s X:\woadp.txt > "%svc%\WOASVC\Result\diskpart.txt" 2>&1
call "%svc%\WOASVC\payload\ServiceSetupImage.cmd" "%svc%\WOASVC\boot.wim" "%svc%\WOASVC\payload" W:\WOA "%svc%\WOASVC\Result"
:End
wpeutil.exe shutdown
'''


def crlf_bytes(text):
    return text.replace('\r\n', '\n').replace('\n', '\r\n').encode('ascii')


def find_firmware():
    """(code, vars template or None) for a 64-bit ARM UEFI virtual machine:
    the distribution's AAVMF/edk2 build, or the one QEMU ships."""
    qemu = shutil.which(QEMU)
    shares = [Path(qemu).resolve().parent.parent / 'share/qemu'] if qemu else []
    shares += [Path('/opt/homebrew/share/qemu'), Path('/usr/local/share/qemu'), Path('/usr/share/qemu')]
    pairs = [(Path('/usr/share/AAVMF/AAVMF_CODE.no-secboot.fd'), Path('/usr/share/AAVMF/AAVMF_VARS.fd')),
             (Path('/usr/share/AAVMF/AAVMF_CODE.fd'), Path('/usr/share/AAVMF/AAVMF_VARS.fd')),
             (Path('/usr/share/edk2/aarch64/QEMU_EFI-pflash.raw'), Path('/usr/share/edk2/aarch64/vars-template-pflash.raw'))]
    pairs += [(s / 'edk2-aarch64-code.fd', None) for s in shares]
    for code, template in pairs:
        if code.is_file():
            return code, (template if template and template.is_file() else None)
    return None


def attach_raw(image):
    """Attach a raw disk image as a block device; returns (device, detach)."""
    if sys.platform == 'darwin':
        out = run('hdiutil', 'attach', '-imagekey', 'diskimage-class=CRawDiskImage', '-nomount', '-plist',
                  image, capture=True, quiet=True).stdout
        devs = [e['dev-entry'] for e in plistlib.loads(out.encode())['system-entities'] if 'dev-entry' in e]
        whole = min(devs, key=len)          # /dev/diskN, before any /dev/diskNsM
        return whole, lambda: run('hdiutil', 'detach', whole, check=False, quiet=True)
    dev = run('losetup', '-fP', '--show', image, capture=True, quiet=True).stdout.strip()
    return dev, lambda: run('losetup', '-d', dev, check=False, quiet=True)


def first_partition(dev):
    if sys.platform == 'darwin':
        info = plistlib.loads(run('diskutil', 'list', '-plist', dev, capture=True, quiet=True).stdout.encode())
        parts = info['AllDisksAndPartitions'][0].get('Partitions', [])
        return '/dev/' + parts[0]['DeviceIdentifier'] if parts else None
    if shutil.which('udevadm'):
        run('udevadm', 'settle', check=False, quiet=True)
    rows = json.loads(run('lsblk', '-J', '--list', '-o', 'PATH,TYPE', dev, capture=True, quiet=True).stdout)
    parts = [r['path'] for r in rows['blockdevices'] if r['type'] == 'part']
    return parts[0] if parts else None


def mount_fat(part, mnt, readonly=False):
    if sys.platform == 'darwin':
        run('diskutil', 'mount', *(['readOnly'] if readonly else []), 'nobrowse', '-mountPoint', mnt, part, quiet=True)
    else:
        run('mount', '-t', 'vfat', '-o', ('ro,' if readonly else '') + 'utf8', part, mnt, quiet=True)


def unmount_fat(mnt):
    if sys.platform == 'darwin':
        mac_unmount(mnt)
    else:
        run('sync', quiet=True)
        run('umount', mnt, quiet=True)


def make_service_disk(image, src, service_wim, boot_wim, payload, mnt):
    """The service VM's disk: FAT32 partition 1 (SERVICE_FAT) and free space."""
    with open(image, 'xb') as f:
        f.truncate(SERVICE_DISK)
    dev, detach = attach_raw(image)
    try:
        if sys.platform == 'darwin':
            run('diskutil', 'partitionDisk', dev, '2', 'MBR', 'FAT32', 'WOASVC', f'{SERVICE_FAT >> 20}M',
                'Free Space', 'free', 'R', quiet=True)
            part = first_partition(dev)
            mac_unmount(part)
        else:
            r = subprocess.run(['sfdisk', '--quiet', dev], input=f'label: dos\n,{SERVICE_FAT >> 20}MiB,c,*\n', text=True)
            if r.returncode:
                die('sfdisk failed on the service disk')
            run('blockdev', '--rereadpt', dev, check=False, quiet=True)
            part = None
            for _ in range(50):
                part = first_partition(dev)
                if part and os.path.exists(part):
                    break
                time.sleep(0.2)
            run('mkfs.vfat', '-F', '32', '-n', 'WOASVC', part, quiet=True)
        mount_fat(part, mnt)
        try:
            for rel in ('efi', 'boot'):
                shutil.copytree(find(src, rel), Path(mnt) / rel, copy_function=shutil.copyfile)
            shutil.copyfile(find(src, 'bootmgr.efi'), Path(mnt) / 'bootmgr.efi')
            (Path(mnt) / 'sources').mkdir()
            shutil.copyfile(service_wim, Path(mnt) / 'sources/boot.wim')
            (Path(mnt) / 'WOASVC.TAG').write_bytes(b'Setup image servicing\r\n')
            (Path(mnt) / 'WOASVC').mkdir()
            shutil.copyfile(boot_wim, Path(mnt) / 'WOASVC/boot.wim')
            shutil.copytree(payload, Path(mnt) / 'WOASVC/payload', copy_function=shutil.copyfile)
            if sys.platform == 'darwin':
                remove_mac_housekeeping(mnt)
        finally:
            unmount_fat(mnt)
    finally:
        detach()


def read_service_disk(image, boot_wim, result, mnt):
    """Copy the serviced boot.wim and the logs back; returns the completion line."""
    dev, detach = attach_raw(image)
    try:
        part = None
        for _ in range(50):
            part = first_partition(dev)
            if part and os.path.exists(part):
                break
            time.sleep(0.2)
        mount_fat(part, mnt, readonly=True)
        try:
            res = Path(mnt) / 'WOASVC/Result'
            if res.is_dir():
                shutil.copytree(res, result, copy_function=shutil.copyfile, dirs_exist_ok=True)
            done = (result / 'completion.txt').read_text(errors='replace').strip() if (result / 'completion.txt').is_file() else ''
            if done == 'COMPLETE':
                shutil.copyfile(Path(mnt) / 'WOASVC/boot.wim', boot_wim)
            return done
        finally:
            unmount_fat(mnt)
    finally:
        detach()


def run_service_vm(image, work):
    code, template = find_firmware()
    vars_fd = work / 'vars.fd'
    if template:
        shutil.copyfile(template, vars_fd)
    else:
        with open(vars_fd, 'wb') as f:
            f.truncate(code.stat().st_size)
    cmd = [QEMU, '-M', 'virt,gic-version=3,acpi=on', '-accel', 'tcg,thread=multi', '-cpu', 'cortex-a76',
           '-m', '4096', '-smp', '4', '-nodefaults', '-nic', 'none', '-display', 'none',
           '-device', 'ramfb', '-device', 'qemu-xhci', '-device', 'usb-kbd',
           '-drive', f'if=pflash,unit=0,format=raw,readonly=on,file={code}',
           '-drive', f'if=pflash,unit=1,format=raw,file={vars_fd}',
           '-drive', f'if=none,format=raw,id=svc,file={image}',
           '-device', 'nvme,drive=svc,serial=WOASVC,bootindex=1',
           '-serial', 'null', '-monitor', 'none', '-no-reboot']
    print(f'  The ISO\'s Setup image runs DISM in a virtual machine; '
          f'this takes about 10 to 40 minutes.', flush=True)
    with open(work / 'qemu.log', 'w') as log:
        proc = subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT)
        start = time.monotonic()
        try:
            while proc.poll() is None:
                minutes = (time.monotonic() - start) / 60
                if minutes > SERVICE_MINUTES:
                    proc.kill()
                    proc.wait()
                    die(f'the servicing virtual machine did not finish in {SERVICE_MINUTES} minutes')
                time.sleep(15)
                print(f'\r  {int(minutes)} min', end='', flush=True)
        except BaseException:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
            raise
    print(f'\r  finished after {int((time.monotonic() - start) / 60)} min', flush=True)
    if proc.returncode:
        die(f'QEMU failed ({proc.returncode}); see {work / "qemu.log"}')


def service_boot_wim(src, payload, work):
    """boot.wim of the ISO with the tablet drivers and \\WOA in image 2, by DISM."""
    src_wim = find(src, 'sources/boot.wim')
    listing = run('wimlib-imagex', 'dir', src_wim, '2', '--path=/Windows/System32', capture=True, quiet=True).stdout
    if any(l.lower().endswith('/winpeshl.ini') for l in listing.splitlines()):
        die('boot.wim already has a winpeshl.ini; use the unmodified official ISO')
    host = run('wimlib-imagex', 'dir', src_wim, SERVICE_IMAGE, capture=True, quiet=True).stdout
    if '/Windows/System32/Dism.exe' not in host:
        die(f'image {SERVICE_IMAGE} of boot.wim has no DISM; use the official Windows 11 ARM64 ISO')
    service_wim = work / 'service.wim'
    run('wimlib-imagex', 'export', src_wim, SERVICE_IMAGE, service_wim, '--boot', quiet=True)
    (work / 'winpeshl.ini').write_bytes(crlf_bytes('[LaunchApps]\n%SYSTEMROOT%\\System32\\cmd.exe, /c %SYSTEMROOT%\\System32\\WoaService.cmd\n'))
    (work / 'WoaService.cmd').write_bytes(crlf_bytes(SERVICE_START))
    cmds = work / 'service-update.txt'
    cmds.write_text(f'add "{work / "winpeshl.ini"}" /Windows/System32/winpeshl.ini\n'
                    f'add "{work / "WoaService.cmd"}" /Windows/System32/WoaService.cmd\n')
    with open(cmds) as f:
        if subprocess.run(['wimlib-imagex', 'update', str(service_wim), '1'], stdin=f, stdout=subprocess.DEVNULL).returncode:
            die('wimlib-imagex update failed on the service image')
    boot_wim = work / 'boot.wim'
    shutil.copyfile(src_wim, boot_wim)
    os.chmod(boot_wim, 0o644)
    disk, mnt, result = work / 'service.img', work / 'service-mnt', work / 'service-result'
    mnt.mkdir()
    result.mkdir()
    make_service_disk(disk, src, service_wim, boot_wim, payload, mnt)
    boot_wim.unlink()
    service_wim.unlink()
    run_service_vm(disk, work)
    done = read_service_disk(disk, boot_wim, result, mnt)
    disk.unlink()
    if done != 'COMPLETE':
        log = result / 'service.log'
        tail = log.read_text(errors='replace').splitlines()[-15:] if log.is_file() else []
        die('servicing the Setup image failed: ' + (done or 'no result') + '\n' + '\n'.join(tail))
    # DISM appends what it saved; write the image out whole, then check it.
    run('wimlib-imagex', 'optimize', boot_wim, quiet=True)
    run('wimlib-imagex', 'verify', boot_wim, quiet=True)
    check_boot_wim(boot_wim, src_wim, payload, result)
    return boot_wim


def check_boot_wim(boot_wim, src_wim, payload, result):
    """Image 1 as in the ISO; image 2 with \\WOA, winpeshl.ini, the
    certificates' settings, each winpe.txt package in its driver store and
    the kit's programs, if any."""
    if run('wimlib-imagex', 'dir', boot_wim, '1', capture=True, quiet=True).stdout != \
            run('wimlib-imagex', 'dir', src_wim, '1', capture=True, quiet=True).stdout:
        die('image 1 of boot.wim changed while servicing image 2')
    tree = run('wimlib-imagex', 'dir', boot_wim, '2', capture=True, quiet=True).stdout.lower()
    for need in ('/woa/woasetup.cmd', '/woa/trust-os.reg', '/woa/winpe.txt', '/woa/driver-versions.txt',
                 '/windows/system32/winpeshl.ini'):
        if need not in tree:
            die(f'{need} missing from image 2 of boot.wim')
    if (payload / 'T70USB.BIN').is_file() and '/woa/t70usb.bin' not in tree:
        die('USB boot profile marker missing from image 2 of boot.wim')
    if (payload / 'WoaUsbMtp.cmd').is_file():
        if '/woa/woausbmtp.cmd' not in tree or '/woa/woausbmtp.acl' not in tree or not any(
                f'/woa/drivers/{name}/t70usbmtp.exe' in tree
                for name in ('mtkusbmtp', 'mtkusbmtpfunction')):
            die('USB file-transfer payload missing from image 2 of boot.wim')
    if (payload / 'apps.txt').is_file():
        names = [n.strip() for n in (payload / 'apps.txt').read_text().splitlines()
                 if n.strip() and not n.strip().startswith(';')]
        for need in ['/woa/apps.txt', '/woa/woaapps.cmd'] + [f'/woa/apps/{n}/{n}.exe'.lower() for n in names]:
            if need not in tree:
                die(f'{need} missing from image 2 of boot.wim')
    for line in (payload / 'winpe.txt').read_text().splitlines():
        line = line.strip()
        if not line or line.startswith(';'):
            continue
        inf = line.replace('\\', '/').split('/')[-1].lower()
        if f'/windows/system32/driverstore/filerepository/{inf}_arm64_' not in tree:
            die(f'{inf} is not in the driver store of image 2')
    print(f'  Setup image: drivers in its store, \\WOA and winpeshl.ini present (logs in {result})', flush=True)

def verify_stick(mnt, src, copied, image, boot_wim, bcd_bytes):
    print('Reading the stick back ...', flush=True)
    bad = [r for r in copied if sha256(mnt / r) != sha256(Path(src) / r)]
    if bad:
        die('files on the stick differ from the ISO: ' + ', '.join(map(str, bad[:5])))
    if sha256(find(mnt, 'sources/boot.wim')) != sha256(boot_wim):
        die('boot.wim on the stick differs from the one made')
    if find(mnt, 'efi/microsoft/boot/bcd').read_bytes() != bcd_bytes:
        die('BCD on the stick differs from the one made')
    h = reghive.Hive(bcd_bytes)
    guid = reghive.bcd_default(h)
    v = h.value(f'Objects\\{guid}\\Elements\\{reghive.TESTSIGNING}', 'Element')
    if v is None or v['data'] != b'\x01':
        die('test signing is not on in the stick BCD')
    expected = {r.as_posix().lower() for r in copied}
    expected |= {find(src, 'sources/boot.wim').relative_to(src).as_posix().lower(),
                 find(src, 'efi/microsoft/boot/bcd').relative_to(src).as_posix().lower()}
    present = set()
    for root, dirs, files in os.walk(mnt):
        for f in files:
            present.add((Path(root) / f).relative_to(mnt).as_posix().lower())
    image_rel = image.relative_to(src).parent.as_posix().lower()
    extra = sorted(p for p in present - expected if not p.startswith(image_rel + '/install'))
    if extra:
        die('the stick has files the ISO does not: ' + ', '.join(extra[:8]))
    sw = sorted(p.name for p in find(mnt, 'sources').iterdir() if p.name.lower().startswith('install'))
    if image.suffix.lower() == '.wim' and image.stat().st_size > FAT32_MAX:
        if any(n.lower() == 'install.wim' for n in sw):
            die('install.wim was copied unsplit')
        first = find(mnt, 'sources/install.swm')
        run('wimlib-imagex', 'verify', first, f'--ref={first.parent}/install*.swm')
    return sw


def release(tmp, src, mnt, detach):
    """Unmount the stick and the ISO, then remove the work folder; never
    remove anything while a volume is still mounted inside it."""
    if os.path.ismount(mnt):
        if sys.platform == 'darwin':
            run('diskutil', 'unmount', mnt, check=False, quiet=True)
        else:
            run('umount', mnt, check=False, quiet=True)
    detach()
    busy = [str(p) for p in (src, mnt) if os.path.ismount(p)]
    if busy:
        print(f'make-usb: still mounted, so {tmp} is left in place: {", ".join(busy)}', file=sys.stderr)
        return
    shutil.rmtree(tmp, ignore_errors=True)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('--iso', required=True, help='official Windows 11 ARM64 ISO from microsoft.com')
    ap.add_argument('--disk', required=True, help='the whole USB disk to erase (/dev/sdX, /dev/diskN)')
    ap.add_argument('--yes', action='store_true', help='do not ask before erasing')
    a = ap.parse_args()
    if sys.platform not in ('darwin', 'linux'):
        die('run make-usb.cmd on Windows')
    if sys.platform == 'linux' and os.geteuid() != 0:
        die('run as root (sudo); the whole disk is erased and the ISO mounted')
    need_tools()
    payload = check_kit()
    iso = Path(a.iso).resolve()
    if not iso.is_file():
        die(f'{iso} not found')
    disk = mac_disk(a.disk) if sys.platform == 'darwin' else linux_disk(a.disk)

    tmp = Path(tempfile.mkdtemp(prefix='woa-usb-'))
    src, mnt, work = tmp / 'iso', tmp / 'usb', tmp / 'work'
    for d in (src, mnt, work):
        d.mkdir()
    detach = lambda: None
    try:
        detach = attach_iso(iso, src)
        image, fields = check_iso(src)
        need = sum(f.stat().st_size for f in Path(src).rglob('*') if f.is_file()) + (64 << 20)
        if disk['size'] < need:
            die(f'{a.disk} is {disk["size"] >> 20} MiB; at least {need >> 20} MiB is needed')
        print(f'ISO: {iso.name} (Setup {fields.get("Build", "").strip()}.{fields.get("Service Pack Build", "").strip()}, '
              f'{fields.get("Default Language", "").strip()})')
        print(f'Disk: {disk["name"]}, {disk["size"] / 1e9:.1f} GB. EVERYTHING ON IT WILL BE ERASED.')
        if not a.yes and input(f'Type the disk name ({a.disk}) to continue: ').strip() != a.disk:
            die('cancelled; nothing written')

        print('Adding the tablet drivers to the Setup image ...', flush=True)
        boot_wim = service_boot_wim(src, payload, work)
        bcd_src = find(src, 'efi/microsoft/boot/bcd')
        bcd_bytes, guid, state = reghive.bcd_testsigning(bcd_src.read_bytes())
        print(f'  BCD: testsigning on for {guid} ({state})')

        print('Erasing and formatting the stick ...', flush=True)
        pdev = format_disk(a.disk, mnt)
        boot_rel = find(src, 'sources/boot.wim').relative_to(src).as_posix().lower()
        image_rel = image.relative_to(src).as_posix().lower()
        bcd_rel = bcd_src.relative_to(src).as_posix().lower()
        print('Copying the ISO files ...', flush=True)
        copied = copy_tree(src, mnt, {boot_rel, image_rel, bcd_rel})
        shutil.copyfile(boot_wim, mnt / find(src, 'sources/boot.wim').relative_to(src))
        (mnt / bcd_src.relative_to(src)).write_bytes(bcd_bytes)
        if image.suffix.lower() == '.wim' and image.stat().st_size > FAT32_MAX:
            print(f'Splitting {image.name} ({image.stat().st_size >> 20} MiB) ...', flush=True)
            run('wimlib-imagex', 'split', image, mnt / image.parent.relative_to(src) / 'install.swm', SPLIT_MIB)
        else:
            shutil.copyfile(image, mnt / image.relative_to(src))
        if sys.platform == 'darwin':
            remove_mac_housekeeping(mnt)
        unmount(mnt, a.disk)
        remount(pdev, mnt)
        parts = verify_stick(mnt, src, copied, image, boot_wim, bcd_bytes)
        unmount(mnt, a.disk)
    finally:
        release(tmp, src, mnt, detach)
    if sys.platform == 'darwin':
        run('diskutil', 'eject', a.disk, check=False)
    print(f'\nDone. {len(copied)} ISO files, install image as {", ".join(parts)}, '
          f'Setup image with the tablet drivers in its driver store, test signing on.')
    print('Plug the stick into the tablet and start it from the stick.')


if __name__ == '__main__':
    main()
