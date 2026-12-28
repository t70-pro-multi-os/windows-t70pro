#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the exact input checks of the integrated Windows driver set."""
from pathlib import Path
import io
import json
import re
import runpy
import shlex
import shutil
import struct
import subprocess
from tempfile import TemporaryDirectory
from unittest.mock import patch
import unittest

INDEX = runpy.run_path(str(Path(__file__).with_name('index-update.py')))
index = INDEX['build_index']
SIGNED = runpy.run_path(str(Path(__file__).with_name('build-signed-update.py')))
build_function = SIGNED['build']


class SetTests(unittest.TestCase):
    def test_build_keeps_the_output_directory_free_for_audio_builder(self):
        with TemporaryDirectory() as tmp:
            output = Path(tmp)
            folder = 'MtkAudio'
            target = output / 'build' / folder
            commands = []

            def build(command, log):
                self.assertFalse(target.exists())
                self.assertIn(str(target), command)
                self.assertTrue(shlex.split(command))
                commands.append(command)
                target.mkdir(parents=True)
                return subprocess.CompletedProcess(command, 0, '')

            globals = build_function.__globals__
            original = globals['BUILDS']
            globals['BUILDS'] = {folder: original[folder]}
            try:
                with patch.dict(globals, {
                    'builder': build,
                    'on_builder': lambda path: str(path),
                }):
                    build_function(output, 'python3', Path(tmp) / 'stock')
            finally:
                globals['BUILDS'] = original
            self.assertEqual(len(commands), 1)

    def setUp(self):
        tmp = TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name) / 'T70 ! input'
        for name in ('Remove.txt', 'Remove-Old.ps1', 'Certs/T70Pro-Setup-Test-CA.cer',
                     'Certs/T70Pro-Setup-Test-Publisher.cer'):
            self.file(name)
        self.file('Set.txt', b'Set: t70-test-1\r\n')
        self.add_driver('MtkUsb')
        self.add_driver('MtkGpio')
        self.add_driver('MtkBattery')

    def file(self, name, data=b'test'):
        p = self.root / name
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes(data)
        return p

    def add_driver(self, name):
        base = 'Drivers/' + name + '/' + name
        content = 'CatalogFile='+name+'.cat\r\n'
        devices = {'MtkUsb': ('HANA67AC', '0.3.11.4'), 'MtkBattery': ('HANA67AE', '0.1.5.4'), 'MtkAudio': ('HANA67AD', '0.3.1.5'),
                   'MtkGpio': ('HANA678A', '0.1.7.2'), 'MtkCameraHub': ('HANA67AB', '0.1.1.1'),
                   'maliwddm': ('HANA678E', '1.0.94.0'), 'mtkvcu': ('HANA67C8', '1.0.94.0'),
                   'malikm': ('HANA678E', '1.0.94.0'), 'MtkDisplay': ('HANA678E', '0.1.4.5')}
        if name in devices:
            hid, version = devices[name]
            content += f'DriverVer=12/12/2026,{version}\r\n%Description%=Install,ACPI\\{hid}\r\n'
        if name == 'maliwddm':
            content += '[SourceDisksFiles]\r\nmaliwddm.sys = 1\r\nmalivk.json=1\r\nmaliwddm.man=1\r\n[Manufacturer]\r\n'
            self.file(base.rsplit('/',1)[0] + '/malivk.json')
            self.file(base+'.man')
        self.file(base+'.inf', content.encode())
        self.file(base+'.cat')
        self.file(base+'.sys')

    def test_output_and_audio_binding(self):
        self.add_driver('MtkCameraHub')
        self.add_driver('MtkAudio')
        self.assertEqual(index(self.root)[1], 5)
        for name, current, previous in (
            ('MtkUsb', b'HANA67AC', b'HANA678D'),
            ('MtkBattery', b'HANA67AE', b'HANA679B'),
            ('MtkAudio', b'HANA67AD', b'HANA6793'),
            ('MtkCameraHub', b'HANA67AB', b'HANA67A8'),
        ):
            inf = self.root / 'Drivers' / name / (name + '.inf')
            valid = inf.read_bytes()
            for invalid in (valid.replace(current, previous),
                            valid.replace(current, current + b',ACPI\\' + previous),
                            valid + b'%Old%=Install,ACPI\\' + previous + b'\r\n'):
                inf.write_bytes(invalid)
                with self.assertRaisesRegex(ValueError, 'hardware ID'):
                    index(self.root)
            inf.write_bytes(valid)

    def test_camera_hub_binds_both_firmware_generations(self):
        self.add_driver('MtkCameraHub')
        inf = self.root / 'Drivers' / 'MtkCameraHub' / 'MtkCameraHub.inf'
        old_inf = inf.read_bytes()
        new_model = b'%Aux%=Install,ACPI\\HANA67AF\r\n'
        self.assertEqual(index(self.root)[1], 4)
        inf.write_bytes(old_inf + new_model)
        with self.assertRaisesRegex(ValueError, 'requires matching mtkcamerahub.inf'):
            index(self.root)
        inf.write_bytes(old_inf.replace(b'HANA67AB', b'HANA67AF'))
        with self.assertRaisesRegex(ValueError, 'hardware ID'):
            index(self.root)
        inf.write_bytes(old_inf + new_model + b'%Obsolete%=Install,ACPI\\HANA67A8\r\n')
        with self.assertRaisesRegex(ValueError, 'hardware ID'):
            index(self.root)

    def test_aux_camera_requires_matching_capture_hub_and_i2c(self):
        hub = ("MtkCameraHub", "0.1.3.1", ("HANA67AB", "HANA67AF"))
        capture = ("MtkCamera", "0.1.0.2", ("HANA67A9", "HANA67AA", "HANA67B1"))
        i2c = ("MtkI2c", "0.1.4.4", ("HANA6789",))

        def write(package, version=None):
            name, minimum, ids = package
            self.add_driver(name)
            text = f"CatalogFile={name}.cat\nDriverVer=12/17/2026,{version or minimum}\n"
            for n, device in enumerate(ids):
                text += f"%Model{n}%=Install,ACPI\\{device}\n"
            self.file(f"Drivers/{name}/{name}.inf", text.encode())

        write(hub)
        with self.assertRaisesRegex(ValueError, "requires matching mtkcamera.inf"):
            index(self.root)
        write(capture)
        with self.assertRaisesRegex(ValueError, "requires matching mtki2c.inf"):
            index(self.root)
        write(i2c)
        self.assertEqual(index(self.root)[1], 6)
        for package, old in zip((hub, capture, i2c), ("0.1.3.0", "0.1.0.1", "0.1.4.3")):
            write(package, old)
            with self.assertRaisesRegex(ValueError, "requires matching"):
                index(self.root)
            write(package)

        for name in ("MtkUsb", "MtkGpio", "MtkBattery"):
            shutil.rmtree(self.root / "Drivers" / name)
        self.add_driver("MtkGnss")
        self.file("Drivers/MtkGnss/libmnl.so")
        self.file("Drivers/MtkGnss/MNL_Config.xml")
        self.assertEqual(index(self.root)[1], 4)
        write(i2c, "0.1.4.3")
        with self.assertRaisesRegex(ValueError, "requires matching mtki2c.inf"):
            index(self.root)

    def test_usb_requires_output_provider(self):
        folder = self.root / 'Drivers/MtkGpio'
        inf = folder / 'MtkGpio.inf'
        inf.write_bytes(inf.read_bytes().replace(b'0.1.7.2', b'0.1.7.1'))
        with self.assertRaisesRegex(ValueError, 'driver version'):
            index(self.root)
        shutil.rmtree(folder)
        with self.assertRaisesRegex(ValueError, 'requires MtkGpio'):
            index(self.root)

    def test_charger_pair(self):
        for driver, version, older in [('MtkBattery', b'0.1.5.4', b'0.1.5.3'),
                                       ('MtkUsb', b'0.3.11.4', b'0.3.11.3')]:
            inf = self.root / 'Drivers' / driver / (driver + '.inf')
            valid = inf.read_bytes()
            inf.write_bytes(valid.replace(version, older))
            with self.assertRaisesRegex(ValueError, 'driver version'):
                index(self.root)
            inf.write_bytes(valid)
        shutil.rmtree(self.root / 'Drivers/MtkBattery')
        with self.assertRaisesRegex(ValueError, 'requires MtkBattery'):
            index(self.root)

    def test_no_pre_contract_builds(self):
        for name in ('MtkUsb', 'MtkCameraHub', 'MtkAudio'):
            self.add_driver(name)
            inf = self.root / 'Drivers' / name / (name + '.inf')
            valid = inf.read_bytes()
            inf.write_bytes(valid.replace(b',0.', b',0.0.0.0 ;'))
            with self.assertRaisesRegex(ValueError, 'driver version'):
                index(self.root)
            inf.write_bytes(valid)

    def test_has_both_hal_certificates_for_the_timer(self):
        self.add_driver('MtkSystTimer')
        with self.assertRaisesRegex(ValueError, 'certificate set'):
            index(self.root)
        self.file('Certs/T70HALROOT.cer')
        with self.assertRaisesRegex(ValueError, 'certificate set'):
            index(self.root)
        self.file('Certs/T70HALEXT.cer')
        digest, count = index(self.root)
        self.assertEqual(count, 4)
        self.assertIn(b'Certs/T70HALROOT.cer', digest)
        self.assertIn(b'Certs/T70HALEXT.cer', digest)

    def test_complete(self):
        self.add_driver('HimaxTouch')
        digest, count = index(self.root)
        self.assertEqual(count, 4)
        self.assertEqual(len(digest.splitlines()), 17)
        self.assertEqual(digest, index(self.root)[0])
        self.file('Drivers/MtkUsb/MtkUsb.sys', b'changed')
        self.assertNotEqual(digest, index(self.root)[0])

    def test_set_identity(self):
        # The installer prints Set.txt, so the index holds it and it names the set.
        self.assertIn(b'  Set.txt', index(self.root)[0])
        for bad in (b'', b'name\r\n', b'Set: \r\n', b'Set: a b\r\n'):
            self.file('Set.txt', bad)
            with self.assertRaisesRegex(ValueError, 'does not name the set'):
                index(self.root)
        (self.root / 'Set.txt').unlink()
        with self.assertRaisesRegex(ValueError, 'does not name the set'):
            index(self.root)

    def test_update_files(self):
        data, count = INDEX['write_update_files'](self.root, 't70-woaupdate-20261222x', 'Source: Windows abc')
        self.assertEqual(count, 3)
        self.assertEqual((self.root / 'Files.sha256').read_bytes(), data)
        self.assertEqual((self.root / 'Set.txt').read_bytes(), b'Set: t70-woaupdate-20261222x\r\nSource: Windows abc\r\n')
        templates = Path(__file__).with_name('WoaUpdate')
        self.assertEqual(INDEX['TEMPLATE'], ('Install.cmd',))
        for name in INDEX['TEMPLATE']:
            self.assertEqual((self.root / name).read_bytes(), (templates / name).read_bytes())
        # Standalone Install.cmd must not rely on external helper scripts and must have no UTF-8 BOM.
        install_bytes = (self.root / 'Install.cmd').read_bytes()
        self.assertFalse(install_bytes.startswith(b'\xef\xbb\xbf'))
        self.assertEqual(install_bytes.count(b'#__PS__'), 1)
        self.assertNotIn(b'Start-T70Admin.ps1', install_bytes)
        self.assertNotIn(b'Stage-Set.ps1', install_bytes)
        self.assertFalse((self.root / 'Start-T70Admin.ps1').exists())
        self.assertFalse((self.root / 'Stage-Set.ps1').exists())
        self.assertFalse((self.root / 'Collect-T70Display.cmd').exists())

    def test_signed_set_contents(self):
        """Every INF this set builds has its build folder; GNSS gets its stock files."""
        for name, (folder, _) in SIGNED['PACKAGES'].items():
            self.assertIn(folder.split('/')[0].removesuffix('-package'), SIGNED['BUILDS'], name)
        self.assertEqual(SIGNED['PACKAGES']['MtkGnss'], ('MtkGnss-package', None))
        commands = []
        with TemporaryDirectory() as tmp, patch.dict(SIGNED['stage_gnss'].__globals__, {
                'builder': lambda command, log: commands.append(shlex.split(command)) or
                subprocess.CompletedProcess(command, 0, ''), 'on_builder': str}):
            SIGNED['stage_gnss'](Path(tmp), 'python3', Path('/stock/vendor.img'))
            self.assertEqual(commands[0][2:], [
                '--report', tmp + '/build/MtkGnss/mtkgnss-verification.json',
                '--vendor-image', '/stock/vendor.img', '--output', tmp + '/build/MtkGnss-package'])

    def test_mtp_service_only_package(self):
        source = Path(__file__).resolve().parents[1] / "MtkUsbMtp/MtkUsbMtpFunction.inf"
        folder = "Drivers/MtkUsbMtp/"
        self.file(folder + source.name, source.read_bytes())
        self.file(folder + "MtkUsbMtpFunction.cat")
        image = bytearray(128)
        image[:2] = b"MZ"
        struct.pack_into("<I", image, 0x3C, 0x40)
        image[0x40:0x46] = b"PE\0\0\x64\xaa"
        executable = self.file(folder + "T70UsbMtp.exe", image)
        manifest, count = index(self.root)
        self.assertEqual(count, 4)
        self.assertIn(b"Drivers/MtkUsbMtp/T70UsbMtp.exe", manifest)

        bogus = self.file(folder + "extra.exe", image)
        with self.assertRaisesRegex(ValueError, "MTP payload"):
            index(self.root)
        bogus.unlink()
        image[0x44:0x46] = b"\x64\x86"
        executable.write_bytes(image)
        with self.assertRaisesRegex(ValueError, "ARM64"):
            index(self.root)

    def test_urs_host_shares_controller_binary(self):
        host = Path(__file__).resolve().parents[1] / "MtkUsb/MtkUsbUrsHost.inf"
        folder = "Drivers/MtkUsbUrsHost/"
        self.file(folder + host.name, host.read_bytes())
        self.file(folder + "MtkUsbUrsHost.cat")
        binary = self.file(folder + "MtkUsb.sys")
        manifest, count = index(self.root)
        self.assertEqual(count, 4)
        self.assertIn(b"Drivers/MtkUsb/MtkUsb.sys", manifest)
        self.assertIn(b"Drivers/MtkUsbUrsHost/MtkUsb.sys", manifest)
        binary.write_bytes(b"different driver")
        with self.assertRaisesRegex(ValueError, "collision"):
            index(self.root)

    def test_missing_catalog(self):
        (self.root / 'Drivers/MtkUsb/MtkUsb.cat').unlink()
        with self.assertRaisesRegex(ValueError, 'Incomplete'):
            index(self.root)

    def test_cross_package_collision(self):
        self.add_driver('HimaxTouch')
        self.file('Drivers/HimaxTouch/mtkusb.SYS')
        with self.assertRaisesRegex(ValueError, 'collision'):
            index(self.root)

    def test_shared_firmware(self):
        for name in ("MtkConn", "MtkWlan"):
            self.add_driver(name)
        first = "Drivers/MtkConn/WIFI_RAM_CODE_soc2_2_1d_1.bin"
        second = "Drivers/MtkWlan/wifi_ram_code_soc2_2_1d_1.BIN"
        self.file(first, b"same firmware")
        other = self.file(second, b"same firmware")
        self.file("Drivers/MtkConn/WIFI_RAM_CODE_soc2_2_1e_1.bin", b"1e firmware")
        manifest, count = index(self.root)
        self.assertEqual(count, 5)
        self.assertIn(first.encode(), manifest)
        self.assertIn(second.encode(), manifest)
        other.write_bytes(b"different firmware")
        with self.assertRaisesRegex(ValueError, "collision"):
            index(self.root)

    def test_wlan_requires_conn_and_both_firmware_bins(self):
        self.add_driver("MtkWlan")
        with self.assertRaisesRegex(ValueError, "requires MtkConn"):
            index(self.root)
        self.add_driver("MtkConn")
        with self.assertRaisesRegex(ValueError, r"WIFI_RAM_CODE_soc2_2_1d_1\.bin"):
            index(self.root)
        self.file("Drivers/MtkConn/WIFI_RAM_CODE_soc2_2_1d_1.bin", b"1d")
        with self.assertRaisesRegex(ValueError, r"WIFI_RAM_CODE_soc2_2_1e_1\.bin"):
            index(self.root)
        # Shared staging in MtkConn satisfies MtkWlan without duplicating files in MtkWlan/.
        self.file("Drivers/MtkConn/WIFI_RAM_CODE_soc2_2_1e_1.bin", b"1e")
        self.assertEqual(index(self.root)[1], 5)
        self.file("Drivers/MtkWlan/WIFI_RAM_CODE_soc2_2_1e_1.bin", b"1e")
        self.assertEqual(index(self.root)[1], 5)

    def test_conn_ships_with_wlan(self):
        # WLAN interface 3: an MtkConn update without MtkWlan would leave WLAN unbound.
        self.add_driver("MtkConn")
        with self.assertRaisesRegex(ValueError, "ship MtkWlan with MtkConn"):
            index(self.root)

    def test_pmic_clients_require_matching_spm(self):
        battery = self.root / "Drivers/MtkBattery/MtkBattery.inf"
        original = battery.read_bytes()
        battery.write_bytes(original.replace(b"0.1.5.4", b"0.1.6.24"))
        with self.assertRaisesRegex(ValueError, "PMIC clients require MtkSpm"):
            index(self.root)
        self.add_driver("MtkSpm")
        spm = self.root / "Drivers/MtkSpm/MtkSpm.inf"
        spm.write_bytes(spm.read_bytes() + b"DriverVer=12/20/2026,0.1.2.12\r\n")
        with self.assertRaisesRegex(ValueError, "PMIC clients require MtkSpm"):
            index(self.root)
        spm.write_bytes(spm.read_bytes().replace(b"0.1.2.12", b"0.1.2.13"))
        self.assertEqual(index(self.root)[1], 4)

    def test_sensor_awake_requires_matching_spm(self):
        self.add_driver("MtkSensors")
        sensor = self.root / "Drivers/MtkSensors/MtkSensors.inf"
        sensor.write_bytes(sensor.read_bytes() + b"DriverVer=12/28/2026,0.2.4.14\r\n")
        with self.assertRaisesRegex(ValueError, "SCP awake transport requires MtkSpm"):
            index(self.root)
        self.add_driver("MtkSpm")
        spm = self.root / "Drivers/MtkSpm/MtkSpm.inf"
        spm.write_bytes(spm.read_bytes() + b"DriverVer=12/28/2026,0.1.2.20\r\n")
        with self.assertRaisesRegex(ValueError, "SCP awake transport requires MtkSpm"):
            index(self.root)
        spm.write_bytes(spm.read_bytes().replace(b"0.1.2.20", b"0.1.2.21"))
        self.assertEqual(index(self.root)[1], 5)
        sensor.write_bytes(sensor.read_bytes().replace(b"0.2.4.14", b"0.2.4.15"))
        with self.assertRaisesRegex(ValueError, "requires MtkSpm 0.1.2.22"):
            index(self.root)
        spm.write_bytes(spm.read_bytes().replace(b"0.1.2.21", b"0.1.2.22"))
        self.assertEqual(index(self.root)[1], 5)
        sensor.write_bytes(sensor.read_bytes().replace(b"0.2.4.15", b"0.2.4.16"))
        with self.assertRaisesRegex(ValueError, "requires MtkSpm 0.1.2.23"):
            index(self.root)
        spm.write_bytes(spm.read_bytes().replace(b"0.1.2.22", b"0.1.2.23"))
        self.assertEqual(index(self.root)[1], 5)

    def test_each_pmic_client_requires_spm(self):
        for name, version in (("MtkButtons", "0.1.5.15"), ("MtkThermal", "0.1.6.5"),
                              ("MtkPmicWake", "0.1.0.7"), ("MtkConn", "0.1.16.26"),
                              ("MtkAudio", "0.3.3.14")):
            with self.subTest(name=name):
                self.add_driver(name)
                inf = self.root / "Drivers" / name / (name + ".inf")
                content = inf.read_text()
                if name == "MtkAudio":
                    content = content.replace("0.3.1.5", version)
                else:
                    content += f"DriverVer=12/20/2026,{version}\n"
                inf.write_text(content)
                with self.assertRaisesRegex(ValueError, "PMIC clients require MtkSpm"):
                    index(self.root)
                shutil.rmtree(inf.parent)

    def test_split_modem_requires_parent_and_both_executors(self):
        self.assertEqual(SIGNED['PACKAGES']['MtkMdmNet'][0], 'MtkMdm/MtkMdmNet')
        for name in ('MtkSpm', 'MtkMdm', 'MtkMdmNet'):
            self.add_driver(name)
            inf = self.root / 'Drivers' / name / (name + '.inf')
            inf.write_bytes((Path(__file__).resolve().parent.parent /
                             ('MtkSpm' if name == 'MtkSpm' else 'MtkWwan') / inf.name).read_bytes())
        self.assertEqual(index(self.root)[1], 6)
        valid = inf.read_bytes()
        for edited in (valid.replace(b'EXEC1', b'EXEC0'), valid.replace(b'EXEC0', b'OTHER'),
                       valid.replace(b'DriverVer=', b'DriverVer=12/01/2026,0.1.5.39\n;')):
            inf.write_bytes(edited)
            with self.assertRaisesRegex(ValueError, "Split modem"):
                index(self.root)
        inf.write_bytes(valid)
        shutil.rmtree(inf.parent)
        with self.assertRaisesRegex(ValueError, "Split modem"):
            index(self.root)

    def test_modem_requires_spm(self):
        self.add_driver("MtkMdm")
        with self.assertRaisesRegex(ValueError, "requires MtkSpm"):
            index(self.root)
        self.add_driver("MtkSpm")
        self.assertEqual(index(self.root)[1], 5)

    def test_modem_boot_rails_requires_matching_spm(self):
        self.add_driver("MtkMdm")
        self.add_driver("MtkSpm")
        mdm = self.root / "Drivers/MtkMdm/MtkMdm.inf"
        spm = self.root / "Drivers/MtkSpm/MtkSpm.inf"
        mdm.write_text(mdm.read_text() + "DriverVer=12/22/2026,0.1.5.24\n")
        spm.write_text(spm.read_text() + "DriverVer=12/21/2026,0.1.2.14\n")
        with self.assertRaisesRegex(ValueError, "Modem boot rail setup requires MtkSpm"):
            index(self.root)
        spm.write_text(spm.read_text().replace("0.1.2.14", "0.1.2.15"))
        self.assertEqual(index(self.root)[1], 5)

    def test_gnss_engine_and_unicode_audio_inf(self):
        self.add_driver('MtkGnss')
        self.add_driver('MtkAudio')
        so = 'Drivers/MtkGnss/libmnl.so'
        xml = 'Drivers/MtkGnss/MNL_Config.xml'
        self.file(so)
        self.file(xml)
        inf = self.root / 'Drivers/MtkAudio/MtkAudio.inf'
        inf.write_text(inf.read_text(), encoding='utf-16')
        manifest, count = index(self.root)
        self.assertEqual(count, 5)
        self.assertIn(so.encode(), manifest)
        self.assertIn(xml.encode(), manifest)
        self.file('Drivers/MtkUsb/libmnl.so')
        with self.assertRaisesRegex(ValueError, 'Unexpected driver file'):
            index(self.root)

    def test_catalog_name(self):
        self.file('Drivers/MtkUsb/MtkUsb.inf', b'CatalogFile=other.cat')
        with self.assertRaisesRegex(ValueError, 'Catalog mismatch'):
            index(self.root)

    def test_no_extraneous_files(self):
        self.file('Drivers/MtkUsb/test.cmd')
        with self.assertRaisesRegex(ValueError, 'Unexpected'):
            index(self.root)

    def test_gpu_contract(self):
        self.add_driver('maliwddm')
        with self.assertRaisesRegex(ValueError, 'ship both'):
            index(self.root)
        self.add_driver('mtkvcu')
        with self.assertRaisesRegex(ValueError, 'requires MtkSpm'):
            index(self.root)
        self.add_driver('MtkSpm')
        self.assertEqual(index(self.root)[1], 6)
        (self.root / 'Drivers/maliwddm/malivk.json').unlink()
        with self.assertRaisesRegex(ValueError, 'Incomplete GPU'):
            index(self.root)

    def test_sd_protection_pair(self):
        shutil.rmtree(self.root / "Drivers")
        self.add_driver("MtkUfs")
        with self.assertRaisesRegex(ValueError, "requires MtkGpio"):
            index(self.root)
        self.add_driver("EmuTpmNv")
        self.assertEqual(index(self.root)[1], 2)
        driver = self.root / "Drivers/EmuTpmNv/EmuTpmNv.sys"
        driver.rename(driver.with_name("unrelated.sys"))
        with self.assertRaisesRegex(ValueError, "missing matching"):
            index(self.root)
        self.add_driver("MtkUsb")
        with self.assertRaisesRegex(ValueError, "requires MtkGpio"):
            index(self.root)

    def test_graphics_only_set(self):
        # The two packages of one build, for a Windows that has the other drivers.
        for name in ('MtkUsb', 'MtkGpio', 'MtkBattery'):
            shutil.rmtree(self.root / 'Drivers' / name)
        self.add_driver('maliwddm')
        with self.assertRaisesRegex(ValueError, 'requires MtkGpio'):
            index(self.root)
        self.add_driver('mtkvcu')
        self.assertEqual(index(self.root)[1], 2)
        self.add_driver('MtkSpm')
        with self.assertRaisesRegex(ValueError, 'requires MtkGpio'):
            index(self.root)

    def test_one_driver_for_the_gpu(self):
        self.add_driver('MtkDisplay')
        self.assertEqual(index(self.root)[1], 4)
        self.add_driver('mtkvcu')
        self.add_driver('MtkSpm')
        self.add_driver('maliwddm')
        with self.assertRaisesRegex(ValueError, 'Conflicting display providers: mtkdisplay.inf, maliwddm.inf'):
            index(self.root)
        shutil.rmtree(self.root / 'Drivers/MtkDisplay')
        self.assertEqual(index(self.root)[1], 6)
        self.add_driver('malikm')
        with self.assertRaisesRegex(ValueError, 'Conflicting'):
            index(self.root)
        shutil.rmtree(self.root / 'Drivers/maliwddm')
        with self.assertRaisesRegex(ValueError, 'Conflicting display providers: malikm.inf'):
            index(self.root)

    def test_graphics_source(self):
        # tools/build-mt6789-arm64.py's source.json names the build in Set.txt.
        source = SIGNED['gpu_source']
        self.assertIsNone(source(self.root))
        record = {'commit': 'ab' * 20, 'dirty': False, 'build': 94, 'user_mode': 'cd' * 6}
        self.file('source.json', json.dumps(record).encode())
        self.assertEqual(source(self.root), 'Graphics: wddm-mali-g52 abababababab build 94, user-mode files cdcdcdcdcdcd')
        self.file('source.json', json.dumps(dict(record, dirty=True)).encode())
        self.assertIn(' build 94 with uncommitted changes, ', source(self.root))

    def test_graphics_only_needs_its_packages(self):
        argv = ['build-signed-update.py', '--name', 't70-graphics-x', '--iso', 'x', '--sign-dir', 'x', '--graphics-only']
        with patch('sys.argv', argv), patch('sys.stderr', io.StringIO()) as error, \
                patch.dict(SIGNED['main'].__globals__, {'builder': None, 'on_builder': str}):  # nothing runs
            with self.assertRaises(SystemExit):
                SIGNED['main']()
        self.assertIn('--graphics-only needs --gpu-drivers', error.getvalue())


if __name__ == '__main__':
    unittest.main()
