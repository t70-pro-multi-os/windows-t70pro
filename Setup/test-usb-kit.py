#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Verify the legacy Setup and full-Windows USB profiles through kit creation."""
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import struct
import sys
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("make_kit", HERE / "make-kit.py")
kit = importlib.util.module_from_spec(spec)
spec.loader.exec_module(kit)
update = runpy.run_path(str(HERE / "make-update.py"))

SETUP_MODELS = {
    "MtkUsb": "HANA67AC", "MtkGpio": "HANA678A", "MtkI2c": "HANA6789",
    "MtkUfs": "HANA678B", "MtkSd": "HANA678C", "HimaxTouch": "HANA8313",
    "MtkBattery": "HANA67AE",
}


def arm64_pe():
    image = bytearray(128)
    image[:2] = b"MZ"
    struct.pack_into("<I", image, 0x3C, 0x40)
    image[0x40:0x46] = b"PE\0\0\x64\xaa"
    return bytes(image)


class UsbKitTests(unittest.TestCase):
    def setUp(self):
        scratch = TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.base = Path(scratch.name)
        self.source = self.base / "drivers"
        self.out = self.base / "kit"
        self.setup_boot = self.base / "legacy.img"
        self.windows_boot = self.base / "urs.img"
        self.auto_boot = self.base / "auto.img"
        self.setup_boot.write_bytes(b"Setup boot fixture")
        self.windows_boot.write_bytes(b"full-Windows boot fixture")
        self.auto_boot.write_bytes(b"automatic USB role fixture")
        for name, hid in SETUP_MODELS.items():
            self.package(name, "ACPI\\" + hid, name + ".sys")
        # MtkBattery reaches the PMIC through the MtkSpm service.
        self.package("MtkSpm", "ACPI\\HANA679A", "MtkSpm.sys")
        for name, (model, filename) in kit.USB_ROLE_PACKAGES.items():
            self.package(name, model, filename)
        mtp = self.package("MtkUsbMtp", kit.MTP_ID, "T70UsbMtp.exe",
                           inf_name="MtkUsbMtpFunction.inf")
        actual = (HERE.parent / "MtkUsbMtp/MtkUsbMtpFunction.inf").read_text()
        mtp.write_text(re.sub(r"(?m)(^DriverVer=[^,]+,).*$", r"\g<1>0.1.0.1", actual))
        (self.source / "T70Pro-Setup-Test-CA.cer").write_bytes(b"root fixture")
        (self.source / "T70Pro-Setup-Test-Publisher.cer").write_bytes(b"publisher fixture")

    def package(self, name, device, filename, inf_name=None):
        folder = self.source / name
        folder.mkdir(parents=True)
        inf = folder / (inf_name or name + ".inf")
        cat = inf.with_suffix(".cat").name
        inf.write_text(f"""[Version]
CatalogFile={cat}
DriverVer=12/16/2026,9.0.0.0
[Manufacturer]
%P%=Models,NTarm64
[Models.NTarm64]
%D%=Install,{device}
[SourceDisksFiles]
{filename}=1
""")
        (folder / cat).write_bytes(b"catalog fixture")
        (folder / filename).write_bytes(arm64_pe())
        return inf

    def firmware(self, path, gpu_accelerated=False, features=None, installed_hashes=None):
        ids = {*SETUP_MODELS.values(), "HANA679A"}
        data = path.read_bytes()
        automatic = data == self.auto_boot.read_bytes()
        if automatic or data == self.windows_boot.read_bytes():
            ids.update(kit.USB_ROLE_IDS)
            aml = b'TCPC\x08_HID\x0dHANA67B2\0URS0\x08_HID\x0dHANA67B3\0'
            if automatic:
                aml += b'\x5b\x80UBHO\x00\x0c\xf0\xf8\xf7\x43\x0a\x04'
            if features is not None:
                features.update(kit.peripheral_features("DSDT", aml))
        tables = {"DSDT": hashlib.sha256(data).hexdigest()}
        if installed_hashes is not None:
            installed_hashes.update(tables)
        return data, tables, ids

    def make(self, args=None):
        if args is None:
            args = ["--boot-b", str(self.setup_boot), "--windows-boot-b", str(self.windows_boot)]
        argv = ["make-kit.py", "--drivers", str(self.source), "--out", str(self.out), *args]
        with patch.object(sys, "argv", argv), patch.object(kit, "paired_firmware", self.firmware):
            with patch.object(kit, "cert_names", lambda data: (
                    (b"root", b"root") if data == b"root fixture" else (b"root", b"publisher"))):
                kit.main()

    def test_reject_setup_without_runtime_charger_owner(self):
        original = self.firmware
        def firmware(path, **kwargs):
            data, tables, ids = original(path, **kwargs)
            if path == self.setup_boot:
                ids = (ids - {"HANA67AE"}) | {"HANA679B"}
            return data, tables, ids
        self.firmware = firmware
        with self.assertRaisesRegex(SystemExit, "charger ownership differs"):
            self.make()
        self.assertFalse(self.out.exists())

    def test_reject_missing_winpe_gpio_for_charger_owner(self):
        original = self.firmware
        def firmware(path, **kwargs):
            data, tables, ids = original(path, **kwargs)
            if path == self.setup_boot:
                ids = ids - {"HANA678A"}
            return data, tables, ids
        self.firmware = firmware
        with self.assertRaisesRegex(SystemExit, "WinPE.*HANA678A"):
            self.make()
        self.assertFalse(self.out.exists())

    def test_update_rechecks_charger_owner_in_setup_image(self):
        self.make()
        original = self.firmware
        def firmware(path, **kwargs):
            data, tables, ids = original(path, **kwargs)
            if path.name == "boot_b.img":
                ids = (ids - {"HANA67AE"}) | {"HANA679B"}
            return data, tables, ids
        output = self.base / "mismatched-update"
        with patch.dict(update["KIT"], {"paired_firmware": firmware}):
            with self.assertRaisesRegex(SystemExit, "charger ownership differs"):
                update["build"](self.out, output)
        self.assertFalse(output.exists())

    def test_equal_host_versions_do_not_excuse_different_binaries(self):
        other = self.source / "MtkUsbUrsHost/MtkUsb.sys"
        other.write_bytes(other.read_bytes() + b"different build")
        with self.assertRaisesRegex(SystemExit, "same MtkUsb.sys"):
            self.make()
        self.assertFalse(self.out.exists())

    def test_both_profiles_in_one_install_kit(self):
        self.make()
        target = self.out / "payload"
        report = json.loads((self.out / "firmware-driver-pair.json").read_text())
        self.assertEqual((self.out / "boot_b.img").read_bytes(), self.setup_boot.read_bytes())
        self.assertEqual((self.out / "windows-boot_b.img").read_bytes(), self.windows_boot.read_bytes())
        self.assertEqual(report["usb_power_acpi_contract"], {
            "battery": "HANA67AE", "gpio": "HANA678A", "i2c": "HANA6789"})
        self.assertEqual(report["windows_boot_b_sha256"],
                         hashlib.sha256(self.windows_boot.read_bytes()).hexdigest())
        self.assertEqual(set(report["windows_target_usb_drivers"]),
                         {*kit.USB_ROLE_PACKAGES, "MtkUsbMtp"})
        for name in report["windows_target_usb_drivers"]:
            self.assertNotIn(name, report["windows_setup_drivers"])
            self.assertIn(name + "\\", (target / "driver-versions.txt").read_text())
            self.assertTrue(any(line.startswith(name + "\\") and line.endswith("|required")
                                for line in (target / "driver-versions.txt").read_text().splitlines()))
        mtp = (target / "WoaUsbMtp.cmd").read_bytes()
        self.assertIn(b"\r\n", mtp)
        self.assertNotIn(b"@MTP_", mtp)
        self.assertIn(b"REG_EXPAND_SZ /d \"%%ProgramData%%\\T70Transfer\"", mtp)
        self.assertLess(mtp.index(b"icacls.exe"), mtp.index(b"/v CurrentConfiguration /t"))
        self.assertIn(b"InterfaceDescriptor", mtp)
        acl = (target / "WoaUsbMtp.acl").read_text(encoding="utf-16-le")
        self.assertEqual(acl.splitlines()[0], "T70Transfer")
        self.assertIn("S-1-5-80-1219649311-3551544549-2997892932-493782532-1975023645", acl)
        self.assertTrue((target / "Drivers/MtkUsbMtp/T70UsbMtp.exe").exists())
        servicer = (target / "ServiceSetupImage.cmd").read_text()
        self.assertIn(r'copy /y "%PAYLOAD%\WoaUsbMtp.cmd" "%MOUNT%\WOA\WoaUsbMtp.cmd"', servicer)
        self.assertIn(r'call "%WOA%\WoaUsbMtp.cmd" "%target%"', (target / "WoaSetup.cmd").read_text())
        with patch.dict(update["KIT"], {"paired_firmware": self.firmware}):
            output = self.base / "update"
            result = update["build"](self.out, output)
        self.assertEqual(result["windows_usb_children"]["MtkUsbMtp"], kit.MTP_ID)
        self.assertEqual(result["windows_boot_sha256"], report["windows_boot_b_sha256"])
        self.assertIn("Drivers/MtkUsbMtp/T70UsbMtp.exe", (output / "Files.sha256").read_text())

    def test_automatic_roles_use_a_single_firmware_and_installed_esp_marker(self):
        self.make(["--boot-b", str(self.auto_boot)])
        target = self.out / "payload"
        report = json.loads((self.out / "firmware-driver-pair.json").read_text())
        self.assertEqual(report["windows_usb_profile"], "auto-urs")
        self.assertEqual(report["windows_usb_children"]["MtkUsbMtp"], kit.MTP_ID)
        self.assertNotIn("windows_boot_b_sha256", report)
        self.assertEqual((self.out / "boot_b.img").read_bytes(), self.auto_boot.read_bytes())
        self.assertEqual((target / "T70USB.BIN").read_bytes(), b"T70URS1\n")
        setup = (target / "WoaSetup.cmd").read_text()
        copied = r'copy /b /y "%WOA%\T70USB.BIN" "%ESP%\EFI\Microsoft\Boot\T70USB.BIN"'
        self.assertIn(copied, setup)
        self.assertLess(setup.index("call :VerifyDrivers"), setup.index(copied))
        self.assertLess(setup.index(r'call "%WOA%\WoaUsbMtp.cmd"'), setup.index("call :UsbBootProfile"))
        missing_fallback = r'if not exist "%ESP%\EFI\Boot\BOOTAA64.EFI" ('
        fallback_copy = r'copy /b /y "%ESP%\EFI\Microsoft\Boot\bootmgfw.efi" "%ESP%\EFI\Boot\BOOTAA64.EFI"'
        self.assertLess(setup.index(missing_fallback), setup.index(fallback_copy))
        self.assertLess(setup.index(fallback_copy), setup.index(copied))
        self.assertNotIn("MtkUsbRole", (target / "winpe.txt").read_text())
        with patch.dict(update["KIT"], {"paired_firmware": self.firmware}):
            result = update["build"](self.out, self.base / "auto-update")
        self.assertEqual(result["windows_usb_profile"], "auto-urs")

    def test_automatic_firmware_can_still_install_a_legacy_driver_set(self):
        for name in kit.USB_ROLE_PACKAGES:
            shutil.rmtree(self.source / name)
        shutil.rmtree(self.source / "MtkUsbMtp")
        self.make(["--boot-b", str(self.auto_boot)])
        report = json.loads((self.out / "firmware-driver-pair.json").read_text())
        self.assertEqual(report["windows_usb_profile"], "auto-legacy")
        self.assertEqual(report["windows_target_usb_drivers"], [])
        self.assertEqual((self.out / "payload/T70USB.BIN").read_bytes(), b"T70USB0\n")
        self.assertFalse((self.out / "payload/WoaUsbMtp.cmd").exists())

    def test_signing_recipe_includes_responder_and_reuses_host_binary(self):
        workspace = self.base / "signing"
        shutil.copytree(self.source, workspace / "share")
        script = workspace / "prepare-sign.py"
        shutil.copyfile(HERE.parent / "Tools/signing/prepare-sign.py", script)
        mode = os.umask(0o077)
        try:
            signing = runpy.run_path(str(script))
        finally:
            os.umask(mode)
        files = signing["package_files"]("MtkUsbMtp")
        binaries = signing["package_binaries"](files)
        self.assertEqual(binaries, ["T70UsbMtp.exe"])
        command = signing["package_sign_commands"](
            "MtkUsbMtp", "MtkUsbMtpFunction.inf", "MtkUsbMtpFunction.cat", binaries, True)
        self.assertIn('verify /pa /c "MtkUsbMtpFunction.cat" "T70UsbMtp.exe"', command)
        self.assertNotIn("SharedMtkUsb.sys", command)
        self.assertTrue(signing["paired_usb_host"]())
        for name in ("MtkUsb", "MtkUsbUrsHost"):
            host = signing["package_sign_commands"](name, name + ".inf", name + ".cat", ["MtkUsb.sys"], True)
            self.assertIn('copy /y "%stage%\\SharedMtkUsb.sys" "MtkUsb.sys"', host)
            self.assertIn(f'verify /pa /c "{name}.cat" "MtkUsb.sys"', host)
        (workspace / "share/MtkUsbUrsHost/MtkUsb.sys").write_bytes(b"different")
        with self.assertRaisesRegex(SystemExit, "same unsigned MtkUsb.sys"):
            signing["paired_usb_host"]()

    def test_full_windows_stack_is_required(self):
        shutil.rmtree(self.source / "MtkUsbFunction")
        with self.assertRaisesRegex(SystemExit, "requires MtkUsbFunction"):
            self.make()
        self.assertFalse(self.out.exists())

    def test_winpe_boot_must_be_legacy(self):
        with self.assertRaisesRegex(SystemExit, "Setup needs legacy USB0"):
            self.make(["--boot-b", str(self.windows_boot)])
        self.assertFalse(self.out.exists())

    def test_legacy_kit_has_no_mtp_provisioning(self):
        for name in kit.USB_ROLE_PACKAGES:
            shutil.rmtree(self.source / name)
        shutil.rmtree(self.source / "MtkUsbMtp")
        self.make(["--boot-b", str(self.setup_boot)])
        self.assertFalse((self.out / "payload/WoaUsbMtp.cmd").exists())
        self.assertFalse((self.out / "windows-boot_b.img").exists())

    def test_old_mtp_cannot_receive_new_export_settings(self):
        inf = self.source / "MtkUsbMtp/MtkUsbMtpFunction.inf"
        inf.write_text(inf.read_text().replace(",0.1.0.1", ",0.1.0.0"))
        with self.assertRaisesRegex(SystemExit, "automatic USB file transfer needs MtkUsbMtpFunction 0.1.0.1"):
            self.make()
        self.assertFalse(self.out.exists())

    def test_partial_firmware_profile_is_rejected(self):
        with self.assertRaisesRegex(SystemExit, "HANA67B2 and URS0 HANA67B3"):
            kit.peripheral_features("DSDT", b'TCPC\x08_HID\x0dHANA67B2\0')


if __name__ == "__main__":
    unittest.main()
