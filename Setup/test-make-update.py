#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise release-to-update conversion offline, using disposable copies."""
from pathlib import Path
import argparse
import hashlib
import runpy
import tempfile

HERE = Path(__file__).resolve().parent
update = runpy.run_path(str(HERE/'make-update.py'))
kit = update['KIT']


def reject(fn, reason):
    try:
        fn()
    except (ValueError, SystemExit) as error:
        assert reason in str(error), (reason, error)
    else:
        raise AssertionError('did not reject: ' + reason)


def verify_update_index(payload, expected_packages):
    data, count = update['INDEX']['build_index'](payload)
    assert (payload/'Files.sha256').read_bytes() == data and count == expected_packages
    # Stage-Set.ps1 belonged to the legacy kit. Check every entry point
    # the current standalone update actually promises to ship.
    assert 'Install.cmd' in update['INDEX']['TEMPLATE']
    for template in update['INDEX']['TEMPLATE']:
        launcher = payload/template
        assert launcher.is_file() and not launcher.is_symlink() and launcher.stat().st_size, template


def test(release):
    original = update['verify_files'](release)
    source = release/'payload/Drivers'
    packages, versions = update['package_inventory'](release/'payload')
    if (release/'payload/Files.sha256').is_file():
        verify_update_index(release/'payload', len(packages))
    features, installed = set(), {}
    boot, tables, ids = kit['paired_firmware'](release/'boot_b.img', features=features, installed_hashes=installed)
    assert {'himax_pen', 'scp_sensors', 'rear_focus', 'radio_temperature'} <= features
    assert set(tables) == set(installed) and installed['DSDT'] == tables['DSDT']
    assert hashlib.sha256(boot).hexdigest() == original['boot_b.img']
    assert not kit['peripheral_features']('T70CAM', b'GPU0')
    bus = b'I2C2\x08_HID\x0dHANA6789\0'
    display_bus = bus.replace(b'I2C2', b'I2C5')
    assert kit['peripheral_features']('DSDT', display_bus) == {'display_i2c5'}
    assert not kit['peripheral_features']('T70CAM', display_bus)
    assert kit['peripheral_features']('T70CAM', bus) == {'camera_i2c2'}
    assert not kit['peripheral_features']('T70CAM', bus.replace(b'I2C2', b'I2C4'))
    reject(lambda: kit['peripheral_features']('T70CAM', b'\x0c\0\\_SB.I2C8\0'), 'only one')
    assert not kit['peripheral_features']('DSDT', b'SNS0\x08_HID\x0dHANA67A0\0')
    with tempfile.TemporaryDirectory() as tmp:
        base = Path(tmp)
        output = base/'WoaUpdate'
        report = update['build'](release, output)
        assert report['packages'] == len(packages) == len(versions)
        assert report['versions'] == versions
        peripherals = {'MtkSensors', 'HimaxTouch', 'MtkButtons', 'MtkBtif', 'MtkThermal', 'MtkCamera', 'MtkCameraHub'}
        if {'camera_i2c2', 'display_i2c5'} & features:
            peripherals.add('MtkI2c')
        if 'pmic_wake' in features:
            peripherals.add('MtkPmicWake')
        assert set(report['windows_target_peripherals']) == peripherals
        platform = {'HANA6799': ('MtkCpu', 'MtkCpu.sys'),
                    'HANA67D0': ('MtkSystTimer', 'HalExtMtkSyst.dll'),
                    'HANA67C0': ('EmuTpmNv', 'EmuTpmNv.sys'),
                    'HANA67C9': ('MtkPmicWake', 'MtkPmicWake.sys')}
        assert set(report['windows_target_platform']) == {platform[hid][0] for hid in platform.keys() & ids}
        index, count = update['INDEX']['build_index'](output)
        assert count == len(packages) and index == (output/'Files.sha256').read_bytes()
        for path in source.rglob('*'):
            if path.is_file():
                assert update['digest'](output/'Drivers'/path.relative_to(source)) == update['digest'](path)
        reject(lambda: update['build'](release, output), 'new output')
        reject(lambda: update['build'](release, release/'WoaUpdate'), 'outside')
        drivers = output/'Drivers'

        def verify():
            return kit['paired_driver_report'](drivers, packages, ids, features=features)

        verify()
        i2c = drivers/'MtkI2c'/packages['MtkI2c']
        saved = i2c.read_bytes()
        encoding = 'utf-16' if saved.startswith((b'\xff\xfe', b'\xfe\xff')) else 'utf-8-sig'
        current = versions['MtkI2c\\'+packages['MtkI2c']]

        def check_bus(bus_features):
            other = features - {'camera_i2c2', 'display_i2c5'}
            return kit['paired_driver_report'](drivers, packages, ids, features=other | bus_features)

        for buses, previous, required in [
                ({'camera_i2c2'}, '0.1.4.2', '0.1.4.3'),
                ({'display_i2c5'}, '0.1.4.3', '0.1.4.4'),
                ({'camera_i2c2', 'display_i2c5'}, '0.1.4.3', '0.1.4.4')]:
            i2c.write_bytes(saved.decode(encoding).replace(current, previous).encode(encoding))
            reject(lambda: check_bus(buses), 'MtkI2c ' + required)
            i2c.write_bytes(saved.decode(encoding).replace(current, required).encode(encoding))
            assert 'MtkI2c' in check_bus(buses)['windows_target_peripherals']
        i2c.write_bytes(saved)
        for name, old in (('MtkSensors', '0.2.1.0'), ('HimaxTouch', '0.1.10.0'),
                          ('MtkCameraHub', '0.1.1.1'), ('MtkBtif', '1.0.8.0'),
                          ('MtkThermal', '0.1.2.0'), ('MtkBattery', '0.1.5.9')):
            inf = drivers/name/packages[name]
            saved = inf.read_bytes()
            encoding = 'utf-16' if saved.startswith((b'\xff\xfe', b'\xfe\xff')) else 'utf-8-sig'
            current = versions[name+'\\'+packages[name]]
            inf.write_bytes(saved.decode(encoding).replace(current, old).encode(encoding))
            reject(verify, name)
            inf.write_bytes(saved)
        buttons = drivers/'MtkButtons'/packages['MtkButtons']
        original_buttons = buttons.read_bytes()
        new_inf = (HERE.parent/'MtkButtons/MtkButtons.inf').read_text()
        for encoding in ('utf-16', 'utf-8'):
            buttons.write_bytes(new_inf.encode(encoding))
            verify()
            for field in ('AddReg=', 'LowerFilters', '0x00010008'):
                assert field in new_inf
                buttons.write_bytes(new_inf.replace(field, 'Unused').encode(encoding))
                reject(verify, 'MtkButtons requires the VHF lower filter')
        buttons.write_bytes(original_buttons)
        touch = drivers/'HimaxTouch/HimaxTouch.inf'
        saved = touch.read_bytes()
        encoding = 'utf-16' if saved.startswith((b'\xff\xfe', b'\xfe\xff')) else 'utf-8-sig'
        touch.write_bytes(saved.decode(encoding).replace('LowerFilters', 'UnusedFilter').encode(encoding))
        reject(verify, 'VHF lower filter')
        touch.write_bytes(saved.decode(encoding).replace('AddReg=', 'Unused=').encode(encoding))
        reject(verify, 'VHF lower filter')
        touch.write_bytes(saved)
        for name in ('MtkCameraHub', 'MtkCamera', 'MtkButtons', 'MtkSensors', 'MtkWlan', 'MtkFm', 'MtkMdm'):
            inf = packages.pop(name)
            reject(verify, name)
            packages[name] = inf
        for hid in sorted(platform.keys() & ids):
            name, binary = platform[hid]
            inf = packages.pop(name)
            reject(verify, name)
            packages[name] = inf
            target = drivers/name/binary
            saved = target.read_bytes()
            target.unlink()
            reject(verify, 'missing ' + binary)
            target.write_bytes(b'MZ')
            reject(verify, 'PE driver')
            wrong_arch = bytearray(saved)
            pe = int.from_bytes(saved[60:64], 'little')
            wrong_arch[pe+4:pe+6] = b'\x64\x86'
            target.write_bytes(wrong_arch)
            reject(verify, 'ARM64 driver')
            target.write_bytes(saved)
        dll = drivers/'MtkSensors/MtkSensors.dll'
        image = dll.read_bytes()
        dll.write_bytes(b'MZ')
        reject(verify, 'PE driver')
        dll.unlink()
        reject(verify, 'missing MtkSensors.dll')
        dll.write_bytes(image)
        verify()
        fixture = base/'hashes'
        fixture.mkdir()
        (fixture/'data').write_bytes(b'a')
        (fixture/'SHA256SUMS.txt').write_text(update['digest'](fixture/'data')+'  data\n')
        assert len(update['verify_files'](fixture)) == 1
        (fixture/'data').write_bytes(b'b')
        reject(lambda: update['verify_files'](fixture), 'mismatch')
        assert original == update['verify_files'](release)
    print(f"PASS: {len(tables)} ACPI tables, {len(packages)} packages, {len(index.splitlines())} indexed files")
    print("PASS: legacy versions, omitted devices, invalid or missing sensor DLL, partial lens data, hash mismatch, output reuse")


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('kit', type=Path)
    test(parser.parse_args().kit)
