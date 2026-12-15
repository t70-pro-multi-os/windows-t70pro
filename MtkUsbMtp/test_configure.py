# SPDX-License-Identifier: BSD-2-Clause-Patent

import codecs
import configparser
import hashlib
import pathlib
import re
import struct
import subprocess
import sys
import tempfile
import unittest

import configure


class ConfigurationTest(unittest.TestCase):
    def test_registry_bindings(self):
        text = configure.render_registry(0x0E8D, 0x2008, "Teclast", "T70Pro_ROW").decode("utf-16")
        root = r"HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Control\USBFN"
        self.assertIn(f"[{root}]\r\n", text)
        self.assertIn('"idVendor"=dword:00000e8d', text)
        self.assertIn('"idProduct"=dword:00002008', text)
        self.assertIn('"IncludeDefaultCfg"=dword:00000000', text)
        self.assertIn(rf"[{root}\Default]" + "\r\n\r\n", text)
        self.assertNotIn(r"\Configurations\Default]", text)
        self.assertLess(text.index('"InterfaceDescriptor"'), text.index('"CurrentConfiguration"'))
        self.assertEqual(text.count('"ClassEndpointRequestEnabled"=dword:00000000'), 2)
        self.assertIn('"CurrentConfiguration"="MtkUsbMtp"', text)
        self.assertIn(rf"[{root}\Configurations\MtkUsbMtp]", text)
        self.assertIn(rf"[{root}\Interfaces\MtkUsbMtp]", text)
        self.assertIn('"InterfaceGUID"="{970AF48D-8898-412F-A0CF-AADF96F4363A}"', text)
        interfaces = re.search(r'"InterfaceList"=hex\(7\):([0-9a-f,]+)', text)[1]
        self.assertEqual(bytes.fromhex(interfaces.replace(",", "")), "MtkUsbMtp\0\0".encode("utf-16-le"))
        descriptor = re.search(r'"InterfaceDescriptor"=hex:([0-9a-f,]+)', text)[1]
        self.assertEqual(bytes.fromhex(descriptor.replace(",", "")), configure.interface_descriptor())

    def test_descriptors_and_controller_limits(self):
        descriptor = configure.interface_descriptor()
        self.assertEqual(descriptor[:9], b"\x09\x04\0\0\x03\x06\x01\x01\0")
        self.assertEqual(len(descriptor), 30)
        endpoints = list(struct.iter_unpack("<BBBBHB", descriptor[9:]))
        self.assertEqual(endpoints, [
            (7, 5, 0x01, 2, 512, 0),
            (7, 5, 0x81, 2, 512, 0),
            (7, 5, 0x82, 3, 0x009C, 6),
        ])
        header = pathlib.Path(__file__).resolve().parents[1] / "MtkUsb" / "FunctionCore.h"
        constants = dict(re.findall(r"#define MTK_MUSB_FUNCTION_(\w+) (0x[0-9a-fA-F]+|\d+)U", header.read_text()))
        self.assertEqual([entry[2] for entry in endpoints], [
            int(constants[name], 0) for name in ("BULK_OUT", "BULK_IN", "INTERRUPT_IN")
        ])
        self.assertEqual(int(constants["EP0_PACKET"], 0), 64)
        # UFX's installed descriptor builder clears 0x80 for interrupt.
        # Its speed updater runs for bulk, and skips the marked interrupt.
        for bulk_packet in (64, 512):
            packets = [bulk_packet if kind == 2 else packet & ~0x80 for _, _, _, kind, packet, _ in endpoints]
            self.assertEqual(packets, [bulk_packet, bulk_packet, 28])
            self.assertLessEqual(packets[2], int(constants["INTERRUPT_MAX_PACKET"], 0))

    def test_registry_strings(self):
        self.assertEqual(configure.registry_string('USB "MTP"\\Test'), r'USB \"MTP\"\\Test')
        for value in ("", "bad\0input", "bad\r\ninput", "x" * 127):
            with self.subTest(value=value), self.assertRaises(ValueError):
                configure.registry_string(value)

    def test_cli_writes_only_requested_file(self):
        script = pathlib.Path(configure.__file__).resolve()
        with tempfile.TemporaryDirectory() as tmp:
            output = pathlib.Path(tmp) / "mtp.reg"
            result = subprocess.run(
                [sys.executable, "-B", str(script), "--output", str(output)],
                capture_output=True,
            )
            self.assertEqual(result.returncode, 2)
            self.assertFalse(output.exists())
            subprocess.run(
                [
                    sys.executable, "-B", str(script),
                    "--vid", "3725", "--pid", "0x2008",
                    "--manufacturer", "Teclast", "--product", "T70Pro_ROW",
                    "--output", str(output),
                ],
                check=True,
            )
            self.assertEqual(list(pathlib.Path(tmp).iterdir()), [output])
            contents = output.read_bytes()
            self.assertTrue(contents.startswith(codecs.BOM_UTF16_LE))
            self.assertIn('"idVendor"=dword:00000e8d\r\n', contents.decode("utf-16"))


    def read_inf(self):
        inf = configparser.ConfigParser(
            interpolation=None, allow_no_value=True, delimiters=("=",)
        )
        inf.optionxform = str
        path = pathlib.Path(__file__).with_name("MtkUsbMtpFunction.inf")
        with path.open(encoding="ascii") as source:
            inf.read_file(source)
        return inf

    def test_oem_model_inherits_inbox_driver(self):
        inf = self.read_inf()
        self.assertEqual(inf["Version"]["Class"], "USB")
        self.assertEqual(inf["Version"]["ClassGuid"], "{36FC9E60-C465-11CF-8056-444553540000}")
        models = inf["Models.NTarm64.10.0...19041"]
        self.assertEqual(list(models.values()), [rf"Install,USBFN\{configure.INTERFACE.upper()}"])
        for section in ("Install.NT", "Install.NT.Services"):
            self.assertEqual(inf[section]["Include"], "genericusbfn.inf")
            self.assertEqual(inf[section]["Needs"], "genericusbfn." + section)

    def test_local_service_trigger_and_acl(self):
        inf = self.read_inf()
        service_name, flags, section = inf["Install.NT.Services"]["AddService"].split(",")
        self.assertEqual(service_name, "T70UsbMtp")
        self.assertEqual(flags, "0")  # genericusbfn owns the PnP association
        service = inf[section]
        self.assertEqual(service["ServiceType"], "0x10")
        self.assertEqual(service["StartType"], "3")
        self.assertEqual(service["StartName"], r'"NT AUTHORITY\LocalService"')
        self.assertEqual(service["ServiceSidType"], "1")
        binary = "T70UsbMtp.exe"
        self.assertEqual(service["ServiceBinary"], rf"%13%\{binary}")
        self.assertEqual(list(inf["SourceDisksFiles"]), [binary])
        files = inf["Install.NT"]["CopyFiles"]
        self.assertEqual(inf["DestinationDirs"][files], "13")
        self.assertEqual(list(inf[files]), [binary])

        trigger = inf[service["AddTrigger"]]
        self.assertEqual(dict(trigger), {
            "TriggerType": "1", "Action": "1", "SubType": configure.INTERFACE_GUID
        })
        security = inf[inf["Install.NT.HW"]["AddReg"]]
        sid_hash = hashlib.sha1(service_name.upper().encode("utf-16-le")).digest()
        sid = "S-1-5-80-" + "-".join(map(str, struct.unpack("<5I", sid_hash)))
        self.assertEqual(sid, "S-1-5-80-1219649311-3551544549-2997892932-493782532-1975023645")
        self.assertIn("HKR,,DeviceCharacteristics,0x00010001,0x100", security)
        self.assertIn(f'HKR,,Security,,"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;IU)(A;;GRGW;;;{sid})"', security)


if __name__ == "__main__":
    unittest.main()
