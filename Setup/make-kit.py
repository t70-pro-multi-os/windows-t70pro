#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the tablet Windows install kit from a signed driver set.

    python3 make-kit.py --drivers SIGNED_DIR [--apps APPS_DIR] --out KIT_DIR

SIGNED_DIR holds one folder per driver package (.inf, .sys, .cat) and the
.cer files they are signed with. APPS_DIR holds one folder per program that
is not a driver, NAME/NAME.exe with the files it needs; such a program goes
to Program Files of the new Windows and must register itself (Start menu,
installed apps) with "NAME.exe /register /quiet" run as SYSTEM. The kit is
what a user downloads: the stick makers for Windows, macOS and Linux, the
install guide, and payload/, from which they add the drivers to the
official ISO's Setup image with DISM (ServiceSetupImage.cmd) and put the
script around Setup in it as X:\\WOA.
"""
import argparse
import hashlib
import json
import lzma
import re
import runpy
import shutil
import struct
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
# Drivers Windows PE needs for Setup, added to the Setup image's driver
# store (winpe.txt), where Plug and Play starts them as Windows PE boots:
# USB (the stick sits behind it), UFS, the buses and pins, SD, and touch
# for the Setup screens. An extension package (Class=Extension, such as the
# MtkUfsPower filter) goes with the package whose devices it extends, so the
# device starts once with both. Every package in the kit goes to the new
# Windows after Setup.
WINPE = ['MtkUsb', 'MtkUfs', 'MtkGpio', 'MtkI2c', 'MtkSd', 'HimaxTouch']
KIT_FILES = ['make-usb.py', 'reghive.py', 'make-usb.cmd', 'make-usb.ps1', 'README.md']
PAYLOAD_SCRIPTS = ['WoaSetup.cmd', 'winpeshl.ini', 'ServiceSetupImage.cmd']
USB_ROLE_IDS = {'HANA67B2', 'HANA67B3'}
USB_ROLE_PACKAGES = {
    'MtkUsbConnector': (r'ACPI\HANA67B2', 'MtkUsbConnector.sys'),
    'MtkUsbRole': (r'ACPI\HANA67B3', 'MtkUsbRole.sys'),
    'MtkUsbUrsHost': (r'URS\HANA67B3&HOST', 'MtkUsb.sys'),
    'MtkUsbFunction': (r'URS\HANA67B3&FUNCTION', 'MtkUsbFunction.sys'),
}
MTP_FOLDERS = {'mtkusbmtp', 'mtkusbmtpfunction'}
MTP_INF = 'mtkusbmtpfunction.inf'
MTP_EXE = 't70usbmtp.exe'
MTP_ID = r'USBFN\MTKUSBMTP'
USB_PROFILE_FILE = 'T70USB.BIN'
USB_PROFILE_MARKERS = {'auto-urs': b'T70URS1\n', 'auto-legacy': b'T70USB0\n'}


def die(msg):
    sys.exit(f'make-kit: {msg}')


def der_items(b, i, end):
    while i < end:
        tag = b[i]
        n = b[i + 1]
        i += 2
        if n & 0x80:
            k = n & 0x7F
            n = int.from_bytes(b[i:i + k], 'big')
            i += k
        yield tag, i, i + n
        i += n


def cert_names(der):
    """(issuer, subject) DER of an X.509 certificate."""
    (tag, s, e), = der_items(der, 0, len(der))
    tag, s, e = next(der_items(der, s, e))       # tbsCertificate
    fields = list(der_items(der, s, e))
    if fields[0][0] == 0xA0:                      # explicit version
        fields = fields[1:]
    issuer, subject = fields[2], fields[4]
    return der[issuer[1]:issuer[2]], der[subject[1]:subject[2]]


def store_blob(der):
    """Certificate as Windows keeps it under SystemCertificates: SHA-1 and DER properties."""
    sha1 = hashlib.sha1(der).digest()
    return struct.pack('<III', 3, 1, 20) + sha1 + struct.pack('<III', 0x20, 1, len(der)) + der


def reg_file(root, certs):
    lines = ['Windows Registry Editor Version 5.00', '']
    for store, der in certs:
        thumb = hashlib.sha1(der).hexdigest().upper()
        lines.append(f'[{root}\\Microsoft\\SystemCertificates\\{store}\\Certificates\\{thumb}]')
        hexes = [f'{b:02x}' for b in store_blob(der)]
        text = '"Blob"=hex:'
        out = []
        for i, h in enumerate(hexes):
            piece = h + (',' if i + 1 < len(hexes) else '')
            if len(text) + len(piece) > 77:
                out.append(text + '\\')
                text = '  '
            text += piece
        out.append(text)
        lines += out + ['']
    return ('\r\n'.join(lines) + '\r\n').encode('utf-16')     # with BOM, as regedit writes


def inf_sections(inf):
    """{lower-case section name: [lines without comments]} of an INF."""
    raw = inf.read_bytes()
    text = raw.decode('utf-16') if raw[:2] in (b'\xff\xfe', b'\xfe\xff') else raw.decode('latin-1')
    sections, current = {}, None
    for line in text.splitlines():
        line = line.split(';', 1)[0].strip()
        if line.startswith('[') and line.endswith(']'):
            current = sections.setdefault(line[1:-1].strip().lower(), [])
        elif line and current is not None:
            current.append(line)
    return sections


def is_extension(inf):
    """True for an extension INF ([Version] Class=Extension)."""
    for line in inf_sections(inf).get('version', []):
        key, _, value = line.partition('=')
        if key.strip().lower() == 'class':
            return value.strip().strip('"').lower() == 'extension'
    return False


def hardware_ids(inf):
    """Device IDs an INF's models sections install on, upper case."""
    sections = inf_sections(inf)
    models = []
    for line in sections.get('manufacturer', []):
        _, _, value = line.partition('=')
        parts = [v.strip() for v in value.split(',')]
        models += [parts[0]] + [f'{parts[0]}.{d}' for d in parts[1:] if d]
    ids = set()
    for name in models:
        for line in sections.get(name.lower(), []):
            _, _, value = line.partition('=')
            ids.update(v.strip().upper() for v in value.split(',')[1:] if v.strip())
    return ids


def check_sd_boot_gpio(src, packages):
    """Reject an SD boot kit that would promote MtkGpio before GPIOClx0101."""
    if not {"MtkSd", "MtkGpio"} <= packages.keys():
        return

    sections = inf_sections(src / "MtkGpio" / packages["MtkGpio"])
    strings = {}
    for line in sections.get("strings", []):
        key, _, value = line.partition("=")
        strings[f"%{key.strip().casefold()}%"] = value.strip().strip('"')

    def resolve(value):
        value = value.strip().strip('"')
        return strings.get(value.casefold(), value)

    for name, entries in sections.items():
        if not name.endswith(".services"):
            continue
        for entry in entries:
            directive, _, value = entry.partition("=")
            fields = [resolve(field).casefold() for field in value.split(",", 3)]
            if directive.strip().casefold() != "addservice" or len(fields) < 3 or fields[0] != "mtkgpio":
                continue
            settings = {}
            for line in sections.get(fields[2], []):
                key, _, value = line.partition("=")
                settings[key.strip().casefold()] = resolve(value)
            start_type = settings.get("starttype", "3")
            boot_flags = settings.get("bootflags", "0")
            try:
                start_type = int(start_type, 16 if start_type.lower().startswith("0x") else 10)
                boot_flags = int(boot_flags, 16 if boot_flags.lower().startswith("0x") else 10)
            except ValueError:
                die("Could not read the MtkGpio INF boot settings for an SD boot kit")
            if start_type == 0 or boot_flags & 0x08:
                die("MtkGpio cannot boot-start on SD because inbox GPIOClx0101 is demand-start")


def winpe_packages(src, packages, *, require_battery=True):
    """The WINPE packages, each preceded by the extension packages for its
    devices, for the Setup image's driver store."""
    extensions = {n for n in packages if is_extension(src / n / packages[n])}
    bases = [n for n in packages if n not in extensions]
    required = WINPE
    if require_battery:
        # BAT0 owns the charger and supplies the USB-C host in Setup.
        power_drivers = ['MtkGpio', 'MtkI2c', 'MtkBattery', 'MtkUsb']
        missing = [name for name in power_drivers if name not in bases]
        if missing:
            die(f'WinPE BAT0 requires base driver packages for {", ".join(missing)}')
        battery_inf = src / 'MtkBattery' / packages['MtkBattery']
        if r'ACPI\HANA67AE' not in hardware_ids(battery_inf):
            die(r'WinPE BAT0 requires MtkBattery to match ACPI\HANA67AE')
        required = power_drivers + [name for name in WINPE if name not in power_drivers]
    order = [n for n in required if n in bases]
    for ext in sorted(extensions):
        ids = hardware_ids(src / ext / packages[ext])
        if not any(ids & hardware_ids(src / n / packages[n]) for n in bases):
            die(f'{ext}: extension package without its base package in the kit')
        loaded = [i for i, n in enumerate(order) if ids & hardware_ids(src / n / packages[n])]
        if loaded:
            order.insert(loaded[0], ext)
    return order


def uses_charger_cooling(dsdt):
    # T70 iASL output for Name (_TZD, Package () { \_SB.GPU0, \_SB.BAT0 }).
    # Older tables have the same HIDs but only the backlight in the zone.
    return b'\x08_TZD\x12\x16\x02\\._SB_GPU0\\._SB_BAT0' in dsdt


def uses_modem_cooling(ssdt):
    # The T70MDM SSDT places MDM0 in the LTE PA thermal zone.
    return b'\x08_TZD\x12\x0c\x01\\._SB_MDM0' in ssdt


def aml_device_hid(data, device, hid):
    """Match a literal _HID on a named device in the selected ACPI table."""
    return (device.encode('ascii') + b'\x08_HID\x0d' + hid.encode('ascii') + b'\0') in data


def peripheral_features(table_id, data):
    """Identify peripheral contracts in the T70 ACPI tables."""
    found = set()
    if table_id == 'T70PWK' and aml_device_hid(data, 'PWK0', 'HANA67C9'):
        found.add('pmic_wake')
    if table_id == 'T70RTC' and aml_device_hid(data, 'RTC0', 'ACPI000E'):
        if all(marker in data for marker in (b'RTMR', b'_STV', b'_CWS')):
            found.add('rtc_timer')
        elif b'\x08_GCP\x0a\x04' in data:
            found.add('rtc_calendar')
    if table_id == 'T70SENS' and aml_device_hid(data, 'SNS0', 'HANA67A0'):
        found.add('scp_sensors')
        # This extended interrupt descriptor is SNS0._CRS in T70SENS:
        # GSIV 502 with the wake bit. Do not classify matching IRQs elsewhere.
        if b'\x89\x06\x00\x11\x01\xf6\x01\x00\x00' in data:
            found.add('scp_sensor_wake')
    if table_id == 'DSDT':
        connector = aml_device_hid(data, 'TCPC', 'HANA67B2')
        controller = aml_device_hid(data, 'URS0', 'HANA67B3')
        if connector != controller:
            die('USB roles require TCPC HANA67B2 and URS0 HANA67B3 together')
        automatic = b'\x5b\x80UBHO\x00\x0c\xf0\xf8\xf7\x43\x0a\x04' in data
        if automatic and not controller:
            die('the automatic USB profile requires both role devices')
        if controller:
            found.add('usb_urs_auto' if automatic else 'usb_urs')
        # The SPM0 resource template contains the DVFSRC Memory32Fixed range.
        # Its _CRS adds this range only after the firmware writes DFS1.
        dvfsrc_range = bytes.fromhex('86 09 00 01 00 20 01 10 00 10 00 00')
        if dvfsrc_range in data:
            ready_branch = b'\x93DVOK\x0cDFS1\xa4\x84SPMRDVRS\x00'
            if not aml_device_hid(data, 'SPM0', 'HANA679A') or ready_branch not in data:
                die('DVFSRC requires the readiness-gated HANA679A resource')
            found.add('vcodec_dvfsrc')
    if table_id == 'DSDT' and b'HXT0\x08_HID\x0dHANA8313\0' in data:
        found.add('himax_pen')
    if table_id == 'DSDT' and b'I2C5\x08_HID\x0dHANA6789\0' in data:
        found.add('display_i2c5')
    if table_id == 'T70CAM':
        if b'I2C2\x08_HID\x0dHANA6789\0' in data:
            found.add('camera_i2c2')
        endpoints = {addr for addr in (12, 14)
                     if bytes([addr, 0]) + b'\\_SB.I2C8\0' in data}
        if len(endpoints) == 1:
            die('CAMS has only one of the two rear lens connections')
        if endpoints:
            found.add('rear_focus')
        aux_hub = b'CAMS\x08_HID\x0dHANA67AF\0' in data
        aux_endpoint = b'CAM2\x08_HID\x0dHANA67B1\0' in data
        if aux_hub != aux_endpoint:
            die('CAMS HANA67AF and CAM2 HANA67B1 must appear together')
        if aux_hub:
            found.add('rear_aux')
    if table_id == 'DSDT' and b'KPD0\x08_HID\x0dHANA6790\0' in data:
        found.add('physical_buttons')
    if table_id == 'T70BTIF' and b'CNTS\x08_HID\x0dHANA679C\0' in data:
        found.add('radio_temperature')
    return found


def paired_firmware(path, gpu_accelerated=False, features=None, installed_hashes=None):
    """Read the ACPI hardware IDs from the exact ARM64 image shipped with Setup."""
    if not path.is_file() or path.stat().st_size != 64 << 20:
        die('boot_b must be a regular 64 MiB image')
    boot = path.read_bytes()
    kernel_size, ramdisk_size, _, header_size = struct.unpack_from('<4I', boot, 8)
    if (boot[:8] != b'ANDROID!' or struct.unpack_from('<I', boot, 40)[0] != 4
            or header_size != 1584 or ramdisk_size != 0
            or not 4 <= kernel_size <= len(boot) - 4096
            or boot[4096:4100] != b'\x02\x21\x4c\x18'):
        die('invalid T70 Pro boot header or payload')
    arm_image = subprocess.run(
        ['lz4', '-dc'], input=boot[4096:4096 + kernel_size], capture_output=True, check=True
    ).stdout
    if len(arm_image) != 0x401000 or arm_image[56:60] != b'ARM\x64':
        die('expected the T70 Pro ARM64 boot shim')
    parse = runpy.run_path(str(HERE.parents[1] / 'Platforms/Teclast/t70proPkg/verify-acpi-fv.py'))
    files, sections = parse['files'], parse['sections']
    outer = files(arm_image[0x1000:])
    [(kind, guided)] = sections(outer['8642f9e8-2005-4199-89f2-0552c6810876'])
    if kind != 2 or guided[:16].hex() != '98584eee143959429d6edc7bd79403cf':
        die('unexpected compression on the firmware volume')
    offset = struct.unpack_from('<H', guided, 16)[0] - 4
    if not 20 <= offset < len(guided):
        die('invalid firmware volume offset')
    [volume] = [data for kind, data in sections(lzma.decompress(guided[offset:])) if kind == 0x17]
    packaged = files(volume)
    if gpu_accelerated:
        try:
            parse['verify_gpu_power_driver'](packaged)
        except (AssertionError, KeyError, struct.error):
            die('the accelerated profile requires the ARM64 GpuPowerDxe in boot_b')
    records = sections(packaged['dc48e1ab-ed92-4cb3-a12f-8149619187ef'])
    tables, ids = {}, set()
    for kind, data in records:
        if kind != 0x19:
            continue
        size = struct.unpack_from('<I', data, 4)[0]
        if not 36 <= size <= len(data):
            die('invalid ACPI table length')
        signature = data[:4].decode('ascii')
        table_id = data[16:24].decode('ascii').rstrip('\0 ') if signature == 'SSDT' else signature
        if table_id in tables:
            die(f'duplicate ACPI table {table_id}')
        tables[table_id] = hashlib.sha256(data[:size]).hexdigest()
        if installed_hashes is not None:
            # Compiled ASLC tables have byte 9 filled by the ACPI installer.
            # Keep the raw hash too. Never normalize the AML payloads.
            installed = bytearray(data[:size])
            if signature not in ('DSDT', 'SSDT') and not installed[9]:
                installed[9] = (-sum(installed)) & 255
            installed_hashes[table_id] = hashlib.sha256(installed).hexdigest()
        if features is not None:
            features.update(peripheral_features(table_id, data[:size]))
        if features is not None and signature == 'DSDT' and uses_charger_cooling(data[:size]):
            features.add('charger_cooling')
        if features is not None and table_id == 'T70MDM' and uses_modem_cooling(data[:size]):
            features.add('modem_cooling')
        if signature in ('DSDT', 'SSDT'):
            # Each project HID is an AML NameOp for _HID with a literal string.
            ids.update(match.decode('ascii') for match in
                       re.findall(rb'\x08_HID\x0d(HANA[0-9A-F]{4})\x00', data[:size]))
    if not {'DSDT', 'FACP', 'T70AUDIO', 'T70CAM'} <= tables.keys() or not ids:
        die('T70 Pro ACPI tables or hardware IDs are missing')
    return boot, tables, ids


def driver_version(inf):
    values = []
    for line in inf_sections(inf).get('version', []):
        name, _, value = line.partition('=')
        if name.strip().lower() == 'driverver':
            values.append(value.partition(',')[2].strip())
    if len(values) != 1 or not re.fullmatch(r'[0-9]{1,5}(?:\.[0-9]{1,5}){3}', values[0]):
        die(f'{inf.name}: expected one numeric four-part INF DriverVer')
    return tuple(map(int, values[0].split('.')))


def check_arm64(image):
    data = image.read_bytes()
    if len(data) < 64 or data[:2] != b'MZ':
        die(f'{image.name} is not a PE driver')
    offset = struct.unpack_from('<I', data, 0x3c)[0]
    if data[offset:offset+6] != b'PE\0\0\x64\xaa':
        die(f'{image.name} is not an ARM64 driver')


def check_mtp_package(inf):
    folder = inf.parent
    if (inf.name.casefold() != MTP_INF or folder.name.casefold() not in MTP_FOLDERS
            or hardware_ids(inf) != {MTP_ID}):
        die(f'Invalid MTP function binding in {inf.name}')
    declared = {line.partition('=')[0].strip().casefold()
                for line in inf_sections(inf).get('sourcedisksfiles', [])}
    files = [p for p in folder.iterdir() if p.suffix.casefold() not in ('.inf', '.cat')]
    if declared != {MTP_EXE} or len(files) != 1 or files[0].name.casefold() != MTP_EXE:
        die(f'Invalid MTP payload for {inf.name}: expected only T70UsbMtp.exe')
    if files[0].is_symlink() or not files[0].is_file():
        die(f'Invalid MTP payload file {files[0].name}')
    check_arm64(files[0])


def usb_role_driver_report(src, packages, firmware_ids, features):
    if not (USB_ROLE_IDS & firmware_ids or 'usb_urs' in features):
        return [], {}
    if not USB_ROLE_IDS <= firmware_ids:
        die('full Windows USB requires TCPC HANA67B2 and URS0 HANA67B3')

    for name, (device, binary) in USB_ROLE_PACKAGES.items():
        folder = src / name
        if name not in packages or hardware_ids(folder / packages[name]) != {device}:
            die(f'full Windows USB requires {name} for {device}')
        image = folder / binary
        if not image.is_file():
            die(f'{name} is missing {binary}')
        check_arm64(image)
    setup_usb = src / 'MtkUsb/MtkUsb.sys'
    if not setup_usb.is_file():
        die('MtkUsb is missing the Setup host controller binary')
    if setup_usb.read_bytes() != (src / 'MtkUsbUrsHost/MtkUsb.sys').read_bytes():
        die('Setup and URS host packages must carry the same MtkUsb.sys')

    required = list(USB_ROLE_PACKAGES)
    children = {name: device for name, (device, _) in USB_ROLE_PACKAGES.items()
                if device.startswith('URS')}
    mtp = [name for name, inf in packages.items() if inf.casefold() == MTP_INF]
    if len(mtp) > 1:
        die('expected only one signed MTP function package')
    if mtp:
        name = mtp[0]
        check_mtp_package(src / name / packages[name])
        required.append(name)
        children[name] = MTP_ID
    return required, children


def usb_power_firmware_pair(setup_ids, windows_ids):
    """Require the same charger owner when Setup hands off to Windows."""
    owner = 'HANA67AE'
    if (owner in setup_ids) != (owner in windows_ids):
        die('WinPE and Windows EFI charger ownership differs (BAT0 HANA67AE)')
    if owner not in setup_ids:
        return None
    required = {owner, 'HANA678A', 'HANA6789'}
    for profile, ids in (('WinPE', setup_ids), ('Windows', windows_ids)):
        if missing := required - ids:
            die(f'{profile} EFI with BAT0 charger owner is missing {", ".join(sorted(missing))}')
    return {'battery': owner, 'gpio': 'HANA678A', 'i2c': 'HANA6789'}


def paired_driver_report(src, packages, firmware_ids, gpu_accelerated=False, features=()):
    automatic_usb = 'usb_urs_auto' in features
    if automatic_usb and not (USB_ROLE_PACKAGES.keys() & packages.keys()
                             or any(inf.casefold() == MTP_INF for inf in packages.values())):
        # This kit will select USB0 on its installed boot volume.
        firmware_ids = firmware_ids - USB_ROLE_IDS
    missing = set(WINPE) - packages.keys()
    if missing:
        die('missing Setup drivers: ' + ', '.join(sorted(missing)))
    names = {name.casefold() for name in packages.values()}
    conflicts = {'mtkdisplay.inf', 'mtkmali.inf', 'mtkmaliboard.inf', 'mtkmalisoc.inf', 'malikm.inf'}
    if 'maliwddm.inf' in names and (names & conflicts or 'mtkspm.inf' not in names):
        die('the Mali display driver needs MtkSpm and exclusive ownership of the display')
    auxiliary_ids = {'HANA67AF', 'HANA67B1'}
    auxiliary = bool(firmware_ids & auxiliary_ids) or 'rear_aux' in features
    if auxiliary:
        if not auxiliary_ids <= firmware_ids or 'HANA67AB' in firmware_ids:
            die('CAM2 firmware requires CAMS HANA67AF and CAM2 HANA67B1')
        features = set(features) | {'rear_aux', 'rear_focus', 'camera_i2c2'}
    camera_hub_id = 'HANA67AF' if auxiliary else 'HANA67AB'
    base_cameras = {'HANA67A9', 'HANA67AA'}
    bindings, providers = {}, {}
    for name, inf_name in packages.items():
        folder = src / name
        inf = folder / inf_name
        ids = {value[5:] for value in hardware_ids(inf) if re.fullmatch(r'ACPI\\HANA[0-9A-F]{4}', value)}
        absent_ids = ids - firmware_ids
        if name == 'MtkCameraHub':
            if 'HANA67AF' in ids and 'HANA67AB' not in ids:
                die('MtkCameraHub for HANA67AF must also bind HANA67AB')
            if camera_hub_id in (ids & firmware_ids):
                absent_ids -= {'HANA67AB', 'HANA67AF'}
        elif name == 'MtkCamera' and base_cameras <= (ids & firmware_ids):
            absent_ids.discard('HANA67B1')
        if absent_ids:
            die(f'{name} advertises IDs absent from boot_b: {", ".join(sorted(absent_ids))}')
        ids &= firmware_ids
        if ids:
            bindings[name] = sorted(ids)
        if not is_extension(inf):
            for device in ids:
                if device in providers:
                    die(f'{device} has two base driver packages: {providers[device]} and {name}')
                providers[device] = name
        for driver in folder.glob('*.sys'):
            check_arm64(driver)
    if 'HANA67AE' in firmware_ids and providers.get('HANA67AE') != 'MtkBattery':
        die('boot_b assigns the charger to BAT0, so its corresponding battery driver is required')
    revisions = {}
    if 'HANA67C9' in firmware_ids:
        features = set(features) | {'pmic_wake'}
    if 'HANA67AE' in firmware_ids:
        revisions.update(MtkBattery=(0, 1, 5, 4), MtkUsb=(0, 3, 11, 4), MtkGpio=(0, 1, 7, 2))
        # BAT0 0.1.6.3 expires the port offer across owner-only D0 cycles.
        # Older USB drivers suppress the identical report BAT0 needs again.
        if driver_version(src / 'MtkBattery' / packages['MtkBattery']) >= (0, 1, 6, 3):
            revisions['MtkUsb'] = (0, 3, 14, 2)
    if {'charger_cooling', 'modem_cooling'}.intersection(features):
        if any(providers.get(hid) != 'MtkThermal' for hid in ('HANA6794', 'HANA679C')):
            die('board cooling requires MtkThermal for NTC0 and the thermistors')
        revisions['MtkThermal'] = (0, 1, 5, 0)
    if 'charger_cooling' in features:
        revisions['MtkBattery'] = (0, 1, 6, 0)
    if 'modem_cooling' in features and providers.get('HANA67B8') != 'MtkMdm':
        die('LTPA cooling requires MtkMdm for MDM0')
    if 'HANA67C8' in firmware_ids:
        gpu_version = (1, 0, 60, 0) if gpu_accelerated else (1, 0, 59, 0)
        revisions.update(maliwddm=gpu_version, mtkvcu=gpu_version, MtkSpm=(0, 1, 2, 0))
        gpu_providers = [('HANA67C8', 'mtkvcu'), ('HANA678E', 'maliwddm')]
        if gpu_accelerated:
            revisions['MtkGpio'] = (0, 1, 7, 2)
            gpu_providers.extend((('HANA679A', 'MtkSpm'), ('HANA678A', 'MtkGpio')))
        for device, provider in gpu_providers:
            if providers.get(device) != provider:
                die(f'boot_b requires {provider} as the sole provider for {device}')
    elif gpu_accelerated:
        die('the accelerated profile requires VCU0 in boot_b')
    radios = ()
    if 'HANA67B8' in firmware_ids:
        radios = (
            ('HANA679A', 'MtkSpm', (0, 1, 2, 2)),
            ('HANA6796', 'MtkConn', (0, 1, 9, 2)),
            ('HANA6795', 'MtkBtif', (1, 0, 7, 0)),
            ('HANA67B0', 'MtkWlan', (0, 1, 0, 2)),
            ('HANA67B8', 'MtkMdm', (0, 1, 5, 4) if 'modem_cooling' in features else (0, 1, 5, 1)),
        )
        for device, name, minimum in radios:
            if providers.get(device) != name:
                die(f'boot_b requires {name} for {device}')
            revisions[name] = minimum
    child_packages = {
        'MtkGnss': (r'MTK\MT6789_GNSS', (0, 2, 0, 0),
                    ('MtkGnss.dll', 'libmnl.so', 'MNL_Config.xml')),
        'MtkFm': (r'MTK\MT6789_FM', (0, 1, 0, 2),
                  ('MtkFm.dll', 'mt6631_fm_v1_patch.bin', 'mt6631_fm_v1_coeff.bin',
                   'mt6635_fm_v1_patch.bin', 'mt6635_fm_v1_coeff.bin')),
    }
    shared_conn = (0, 1, 10, 0)
    child_bindings = {}
    target_radios = [name for _, name, _ in radios]
    shared_children = (
        'MtkFm' in packages
        or ('MtkGnss' in packages and
            driver_version(src / 'MtkGnss' / packages['MtkGnss']) >= child_packages['MtkGnss'][1])
        or ('MtkConn' in packages and driver_version(src / 'MtkConn' / packages['MtkConn']) >= shared_conn)
    )
    if shared_children:
        for device, name, minimum in (
            ('HANA679A', 'MtkSpm', (0, 1, 2, 2)),
            ('HANA6796', 'MtkConn', shared_conn),
            ('HANA6795', 'MtkBtif', (1, 0, 8, 0)),
            ('HANA67AD', 'MtkAudio', (0, 3, 2, 0)),
        ):
            if providers.get(device) != name:
                die(f'GNSS and FM require {name} for {device}')
            revisions[name] = minimum
            target_radios.append(name)
        for name, (device, minimum, files) in child_packages.items():
            folder = src / name
            if name not in packages or hardware_ids(folder / packages[name]) != {device}:
                die(f'GNSS and FM require {name} for {device}')
            for filename in files:
                if not (folder / filename).is_file():
                    die(f'{name} is missing {filename}')
            dll = (folder / files[0]).read_bytes()
            if len(dll) < 64 or dll[:2] != b'MZ':
                die(f'{files[0]} is not a PE driver')
            offset = struct.unpack_from('<I', dll, 0x3c)[0]
            if dll[offset:offset + 6] != b'PE\0\0\x64\xaa':
                die(f'{files[0]} is not an ARM64 UMDF driver')
            revisions[name] = minimum
            child_bindings[name] = device
            target_radios.append(name)
    # These anchors have their own Windows providers. They can be absent
    # from older firmware. If present, verify the actual destination files
    # even when producing an update without running the WinPE kit builder.
    platform_packages = []
    for hid, name, binary in (
        ('HANA6799', 'MtkCpu', 'MtkCpu.sys'),
        ('HANA67D0', 'MtkSystTimer', 'HalExtMtkSyst.dll'),
        ('HANA67C0', 'EmuTpmNv', 'EmuTpmNv.sys'),
        ('HANA67C9', 'MtkPmicWake', 'MtkPmicWake.sys'),
    ):
        if hid not in firmware_ids:
            continue
        if providers.get(hid) != name:
            die(f'boot_b requires {name} for {hid}')
        image = src / name / binary
        if not image.is_file():
            die(f'{name} is missing {binary}')
        if image.suffix.lower() == '.dll':
            check_arm64(image)
        platform_packages.append(name)
    # A device can retain its ID while the expected report format, child
    # endpoints or cooling callbacks change. Check the boot image in hand.
    peripheral_packages = []
    # Wake-capable SNS0 requires the SensorsCx wake callbacks. Timer-capable
    # RTC AML also requires the PMIC client's TAD wake-attribution command.
    sensor_version = (0, 2, 4, 4) if 'scp_sensor_wake' in features else (0, 2, 4, 2)
    pmic_wake_version = (0, 1, 0, 2) if 'rtc_timer' in features else (0, 1, 0, 0)
    for feature, device, name, minimum, binary in (
        ('vcodec_dvfsrc', 'HANA679A', 'MtkSpm', (0, 1, 2, 3), 'MtkSpm.sys'),
        ('pmic_wake', 'HANA67C9', 'MtkPmicWake', pmic_wake_version, 'MtkPmicWake.sys'),
        ('scp_sensors', 'HANA67A0', 'MtkSensors', sensor_version, 'MtkSensors.dll'),
        ('himax_pen', 'HANA8313', 'HimaxTouch', (0, 1, 12, 1), 'HimaxTouch.sys'),
        ('physical_buttons', 'HANA6790', 'MtkButtons', (0, 1, 5, 0), 'MtkButtons.sys'),
        ('display_i2c5', 'HANA6789', 'MtkI2c', (0, 1, 4, 4), 'MtkI2c.sys'),
        ('camera_i2c2', 'HANA6789', 'MtkI2c', (0, 1, 4, 3), 'MtkI2c.sys'),
        ('rear_focus', camera_hub_id, 'MtkCameraHub', (0, 1, 1, 2), 'MtkCameraHub.sys'),
        ('rear_focus', 'HANA67A9', 'MtkCamera', (0, 1, 0, 0), 'MtkCamera.sys'),
        ('rear_focus', 'HANA67AA', 'MtkCamera', (0, 1, 0, 0), 'MtkCamera.sys'),
        ('rear_aux', 'HANA67AF', 'MtkCameraHub', (0, 1, 3, 1), 'MtkCameraHub.sys'),
        ('rear_aux', 'HANA67B1', 'MtkCamera', (0, 1, 0, 2), 'MtkCamera.sys'),
        ('rear_aux', 'HANA6789', 'MtkI2c', (0, 1, 4, 4), 'MtkI2c.sys'),
        ('radio_temperature', 'HANA6795', 'MtkBtif', (1, 0, 9, 0), 'MtkBtif.sys'),
        ('radio_temperature', 'HANA679C', 'MtkThermal', (0, 1, 5, 0), 'MtkThermal.sys'),
    ):
        if feature not in features:
            continue
        if providers.get(device) != name:
            die(f'{feature} requires {name} for {device}')
        revisions[name] = max(minimum, revisions.get(name, ()))
        image = src / name / binary
        if not image.is_file():
            die(f'{name} is missing {binary}')
        if name == 'HimaxTouch' or (name == 'MtkButtons' and
                                   driver_version(src / name / packages[name]) >= (0, 1, 5, 3)):
            sections = inf_sections(src / name / packages[name])
            hw_lists = [ref.strip().lower() for line in sections.get('install.nt.hw', [])
                        if line.partition('=')[0].strip().lower() == 'addreg'
                        for ref in line.partition('=')[2].split(',')]
            if not any(re.fullmatch(r'HKR\s*,\s*,\s*"?LowerFilters"?\s*,\s*0x00010008\s*,\s*"?vhf"?',
                                    line, re.I)
                       for key in hw_lists for line in sections.get(key, [])):
                die(f'{name} requires the VHF lower filter')
        if image.suffix.lower() == '.dll':
            check_arm64(image)
        if name not in peripheral_packages:
            peripheral_packages.append(name)
    for name, minimum in revisions.items():
        if name not in packages or driver_version(src / name / packages[name]) < minimum:
            version = '.'.join(map(str, minimum))
            die(f'boot_b requires {name} {version} or newer')
    usb_required, usb_children = usb_role_driver_report(src, packages, firmware_ids, features)
    if automatic_usb:
        usb_profile = 'auto-urs' if usb_required else 'auto-legacy'
    else:
        usb_profile = 'urs' if usb_required else 'legacy'
    return {'driver_bindings': bindings,
            'windows_usb_profile': usb_profile,
            'windows_target_usb_drivers': usb_required,
            'windows_usb_children': usb_children,
            'windows_target_platform': platform_packages,
            'windows_target_peripherals': peripheral_packages,
            'firmware_ids_without_a_package': sorted(firmware_ids - providers.keys()),
            'windows_radio_children': child_bindings,
            'windows_target_radio_drivers': list(dict.fromkeys(target_radios))}



def driver_versions(src, packages, required):
    """Relative INF paths, normalized DriverVer versions, and boot requirement."""
    if len({n.casefold() for n in packages}) != len(packages):
        die('package folders differ only by case')
    if len({inf.casefold() for inf in packages.values()}) != len(packages):
        die('driver INF basenames must be unique regardless of case')

    order = required + sorted(packages.keys() - set(required))
    rows = ['; relative INF|version|requirement']
    for name in order:
        inf = packages[name]
        for component in (name, inf):
            if not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9_.-]*', component) or component.endswith('.'):
                die(f'{name}: unsupported package or INF name {component}')
        version = '.'.join(map(str, driver_version(src / name / inf)))
        kind = 'required' if name in required else 'optional'
        rows.append(f'{name}\\{inf}|{version}|{kind}')
    return ('\r\n'.join(rows) + '\r\n').encode('ascii')


def app_names(apps):
    """Program folders of APPS_DIR, each NAME/NAME.exe."""
    names = []
    for d in sorted(p for p in apps.iterdir() if p.is_dir()):
        if not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9_.-]*', d.name) or d.name.endswith('.'):
            die(f'{d.name}: unsupported program folder name')
        if not (d / f'{d.name}.exe').is_file():
            die(f'{d.name}: expected {d.name}/{d.name}.exe')
        names.append(d.name)
    if not names:
        die(f'{apps}: no program folders')
    if len({n.casefold() for n in names}) != len(names):
        die('program folders differ only by case')
    return names


def crlf(path):
    return path.read_text().replace('\r\n', '\n').replace('\n', '\r\n').encode('ascii')


def add_apps(payload, apps):
    """payload/Apps/NAME for each program, apps.txt listing them, and
    WoaApps.cmd, which registers them on the new Windows."""
    names = app_names(apps)
    for name in names:
        shutil.copytree(apps / name, payload / 'Apps' / name)
    (payload / 'apps.txt').write_bytes(
        ('; programs copied to Program Files of the new Windows and registered when Setup ends\r\n' +
         ''.join(f'{n}\r\n' for n in names)).encode('ascii'))
    (payload / 'WoaApps.cmd').write_bytes(crlf(HERE / 'WoaApps.cmd'))
    return names


def mtp_setup_script():
    composition = runpy.run_path(str(HERE.parent / 'MtkUsbMtp/configure.py'))
    template = (HERE / 'WoaUsbMtp.cmd').read_text(encoding='ascii')
    replacements = {
        'CONFIGURATION': composition['CONFIGURATION'],
        'INTERFACE': composition['INTERFACE'],
        'INTERFACE_GUID': composition['INTERFACE_GUID'],
        'INTERFACE_DESCRIPTOR': composition['interface_descriptor']().hex(),
    }
    for name, value in replacements.items():
        template = template.replace(f'@MTP_{name}@', value)
    return template.replace('\n', '\r\n').encode('ascii')


def mtp_setup_acl():
    # icacls /restore consumes the numeric service SID without resolving
    # the offline service in the running (WinPE) system.
    sid_parts = struct.unpack('<5I', hashlib.sha1('T70USBMTP'.encode('utf-16-le')).digest())
    sid = 'S-1-5-80-' + '-'.join(map(str, sid_parts))
    permissions = ('D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)'
                   f'(A;OICI;0x1301bf;;;IU)(A;OICI;0x1301bf;;;{sid})')
    return f'T70Transfer\r\n{permissions}\r\n'.encode('utf-16-le')


def signed_packages(src):
    packages = {}
    for folder in sorted(p for p in src.iterdir() if p.is_dir()):
        infs = list(folder.glob('*.inf'))
        if len(infs) != 1 or not list(folder.glob('*.cat')):
            die(f'{folder.name}: expected one .inf with its .cat')
        inf = infs[0]
        if inf.name.casefold() == MTP_INF:
            check_mtp_package(inf)
        elif not (list(folder.glob('*.sys')) or list(folder.glob('*.dll'))):
            die(f'{folder.name}: expected a .sys or .dll payload')
        packages[folder.name] = inf.name
    return packages


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('--drivers', required=True, type=Path)
    ap.add_argument('--apps', type=Path, help='programs for the new Windows, one NAME/NAME.exe folder each')
    ap.add_argument('--out', required=True, type=Path)
    ap.add_argument('--require-all', action='store_true', help='verify every selected driver in the installed Windows image')
    ap.add_argument('--boot-b', type=Path, help='verify and include the T70 boot_b image used for Setup')
    ap.add_argument('--windows-boot-b', type=Path,
                    help='verify and include a separate full-Windows URS boot_b image')
    ap.add_argument('--gpu-accelerated', action='store_true',
                    help='pair the display, VCU, GPIO, and SPM drivers with GPU firmware')
    a = ap.parse_args()
    if a.gpu_accelerated and a.boot_b is None:
        ap.error('--gpu-accelerated requires --boot-b')
    if a.windows_boot_b and a.boot_b is None:
        ap.error('--windows-boot-b requires a separate --boot-b for Setup')
    src = a.drivers.resolve()
    if a.out.exists():
        die(f'{a.out} exists; give a new folder')
    apps_dir = a.apps.resolve() if a.apps else None
    if apps_dir:
        app_names(apps_dir)

    packages = signed_packages(src)
    if 'MtkUsb' not in packages:
        die('no MtkUsb package; the stick cannot be read without it')
    require_battery = True
    runtime_boot = None
    power_contract = None
    if a.boot_b:
        features = set()
        boot, tables, ids = paired_firmware(
            a.boot_b, gpu_accelerated=a.gpu_accelerated and not a.windows_boot_b, features=features)
        if 'usb_urs' in features:
            die('Setup needs legacy USB0 firmware in --boot-b; pass the URS image as --windows-boot-b')
        setup_ids = ids
        require_battery = 'HANA67AE' in setup_ids
        if a.windows_boot_b:
            features = set()
            runtime_boot, runtime_tables, ids = paired_firmware(
                a.windows_boot_b, gpu_accelerated=a.gpu_accelerated, features=features)
            if 'usb_urs' not in features:
                die('--windows-boot-b must contain the full-Windows USB role profile')
        power_contract = usb_power_firmware_pair(setup_ids, ids)
    check_sd_boot_gpio(src, packages)
    order = winpe_packages(src, packages, require_battery=require_battery)
    required = order.copy()
    mtp_payload = None
    usb_profile_marker = None
    if a.boot_b:
        pairing = paired_driver_report(src, packages, ids, gpu_accelerated=a.gpu_accelerated, features=features)
        if 'charger_cooling' in features:
            pairing['skin_cooling_drivers'] = ['MtkThermal', 'MtkBattery']
        if 'modem_cooling' in features:
            pairing['ltepa_cooling_drivers'] = ['MtkThermal', 'MtkMdm']
        if features.intersection({'modem_cooling', 'charger_cooling'}) and 'MtkThermal' not in required:
            required.append('MtkThermal')
        pairing.update(boot_b_sha256=hashlib.sha256(boot).hexdigest(),
                       acpi_tables=tables, windows_setup_drivers=order)
        if power_contract is not None:
            pairing['usb_power_acpi_contract'] = power_contract
        if runtime_boot is not None:
            pairing.update(windows_boot_b_sha256=hashlib.sha256(runtime_boot).hexdigest(),
                           windows_acpi_tables=runtime_tables)
        required.extend(name for name in pairing['windows_target_usb_drivers'] if name not in required)
        usb_profile_marker = USB_PROFILE_MARKERS.get(pairing['windows_usb_profile'])
        for name, child_id in pairing['windows_usb_children'].items():
            if child_id == MTP_ID:
                if driver_version(src / name / packages[name]) < (0, 1, 0, 1):
                    die('automatic USB file transfer needs MtkUsbMtpFunction 0.1.0.1 for the installed Windows export path')
                mtp_payload = mtp_setup_script()
        required.extend(name for name in pairing['windows_target_radio_drivers'] if name not in required)
        required.extend(name for name in pairing['windows_target_peripherals'] if name not in required)
        # Destination Windows only. Do not add platform packages to WinPE.
        required.extend(name for name in pairing['windows_target_platform'] if name not in required)
    if a.require_all:
        required.extend(sorted(packages.keys() - set(required)))
    versions = driver_versions(src, packages, required)

    certs = []
    for c in sorted(src.glob('*.cer')):
        der = c.read_bytes()
        issuer, subject = cert_names(der)
        certs.append(('ROOT' if issuer == subject else 'TrustedPublisher', der))
    if not any(s == 'ROOT' for s, _ in certs) or not any(s == 'TrustedPublisher' for s, _ in certs):
        die('expected the test root (.cer, self-signed) and the publisher (.cer) next to the packages')

    out = a.out
    payload = out / 'payload'
    (payload / 'Drivers').mkdir(parents=True)
    for name in packages:
        shutil.copytree(src / name, payload / 'Drivers' / name)
    (payload / 'winpe.txt').write_bytes(
        ('; drivers added to the Setup image (DISM /Add-Driver)\r\n' +
         ''.join(f'{n}\\{packages[n]}\r\n' for n in order)).encode('ascii'))
    (payload / 'driver-versions.txt').write_bytes(versions)
    (payload / 'certs').mkdir()
    for c in sorted(src.glob('*.cer')):
        shutil.copyfile(c, payload / 'certs' / c.name)
    # For a SOFTWARE hive loaded as HKLM\\WOAOS: the Setup image's, then the new Windows'.
    (payload / 'trust-os.reg').write_bytes(reg_file('HKEY_LOCAL_MACHINE\\WOAOS', certs))
    for f in PAYLOAD_SCRIPTS:
        (payload / f).write_bytes(crlf(HERE / f))
    if usb_profile_marker is not None:
        (payload / USB_PROFILE_FILE).write_bytes(usb_profile_marker)
    if mtp_payload is not None:
        (payload / 'WoaUsbMtp.cmd').write_bytes(mtp_payload)
        (payload / 'WoaUsbMtp.acl').write_bytes(mtp_setup_acl())
    apps = add_apps(payload, apps_dir) if apps_dir else []
    for f in KIT_FILES:
        if f.endswith(('.cmd', '.ps1')):
            (out / f).write_bytes(crlf(HERE / f))
        else:
            shutil.copyfile(HERE / f, out / f)

    if a.boot_b:
        (out / 'boot_b.img').write_bytes(boot)
        if runtime_boot is not None:
            (out / 'windows-boot_b.img').write_bytes(runtime_boot)
        (out / 'firmware-driver-pair.json').write_text(json.dumps(pairing, indent=2) + '\n')
        if a.require_all and {'HANA67AC', 'HANA67AE'} <= ids:
            update = runpy.run_path(str(HERE / 'index-update.py'))
            _, count = update['write_update_files'](payload)
            if count != len(packages):
                die('update index package count differs from the release')

    sums = []
    for p in sorted(out.rglob('*')):
        if p.is_file():
            sums.append(f'{hashlib.sha256(p.read_bytes()).hexdigest()}  {p.relative_to(out).as_posix()}')
    (out / 'SHA256SUMS.txt').write_text('\n'.join(sums) + '\n')
    print(f'kit: {out} ({len(packages)} driver packages, Setup image gets {", ".join(order)}; '
          f'{len(certs)} certificates' + (f'; programs {", ".join(apps)}' if apps else '') + ')')


if __name__ == '__main__':
    main()
