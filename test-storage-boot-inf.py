#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check tracked Windows storage and WinPE boot service settings."""
from pathlib import Path

root = Path(__file__).resolve().parent
ufs = (root / "MtkUfs/MtkUfs.inf").read_text()
power = (root / "MtkUfsPower/MtkUfsPower.inf").read_text()
sd = (root / "MtkSd/MtkSd.inf").read_text()
usb = (root / "MtkUsb/MtkUsb.inf").read_text()
usb_urs = (root / "MtkUsb/MtkUsbUrsHost.inf").read_text()
usb_connector = (root / "MtkUsb/MtkUsbConnector.inf").read_text()
i2c = (root / "MtkI2c/MtkI2c.inf").read_text()
gpio = (root / "MtkGpio/MtkGpio.inf").read_text()

def section(text, name):
    lines = text.splitlines()
    marker = "[" + name + "]"
    try:
        start = next(i for i, line in enumerate(lines) if line.strip() == marker) + 1
    except StopIteration:
        raise AssertionError("missing INF section: " + name)
    values = {}
    for line in lines[start:]:
        line = line.split(";", 1)[0].strip()
        if line.startswith("[") and line.endswith("]"):
            break
        if "=" in line:
            key, value = line.split("=", 1)
            values[key.strip().lower()] = value.strip()
    return values

def has_id(text, hardware_id):
    return "%Description%=Install,ACPI" + chr(92) + hardware_id in text

for label, text, version in (("MtkUfs", ufs, "12/19/2026,0.3.4.5"),
                             ("MtkUfsPower", power, "12/18/2026,0.2.6.4")):
    assert has_id(text, "HANA678B"), label
    service = section(text, "Service")
    assert service.get("servicetype") == "1", label
    assert service.get("starttype") == "0", label
    assert service.get("errorcontrol") == "1", label
    assert service.get("servicebinary") == "%13%" + chr(92) + label + ".sys", label
    assert section(text, "Version").get("driverver") == version, label

assert section(ufs, "Service").get("loadordergroup") == "SCSI Miniport"
assert section(ufs, "Service").get("addreg") == "ServiceReg"
service_reg = [l.strip() for l in ufs.split("[ServiceReg]", 1)[1].split("[", 1)[0].splitlines() if l.strip() and not l.strip().startswith(";")]
assert service_reg == ['HKR,"Parameters\\PnpInterface","17",0x00010001,0x00000001',
                       'HKR,"Parameters","BusType",0x00010001,0x00000013',
                       'HKR,"Parameters\\Device",,0x00000010'], service_reg
assert section(power, "Install.NT.Filters").get("addfilter") == "MtkUfsPower,,UfsPowerFilter"
assert section(power, "UfsPowerFilter").get("filterposition") == "Upper"

assert has_id(sd, "HANA6792")
assert section(sd, "Version").get("driverver") == "12/21/2026,0.2.15.10"
sd_service = section(sd, "Service")
assert sd_service.get("servicetype") == "1"
assert sd_service.get("starttype") == "3"
assert sd_service.get("bootflags") == "0x88"
assert sd_service.get("loadordergroup") == "System Bus Extender"

assert has_id(gpio, "HANA678A")
assert section(gpio, "Version").get("driverver") == "12/21/2026,0.1.7.11"
gpio_service = section(gpio, "Service")
assert gpio_service.get("servicetype") == "1"
assert gpio_service.get("starttype") == "3"
# WinPE only (0x80); must NOT set 0x08 (SD boot) because inbox GPIOClx0101
# is demand-start without BootFlags and fails 0x5A before \SystemRoot mounts.
assert gpio_service.get("bootflags") == "0x80"
assert (int(gpio_service["bootflags"], 0) & 0x08) == 0

assert has_id(usb, "HANA67AC") and not has_id(usb, "HANA678D")
assert section(usb, "Version").get("driverver") == "12/21/2026,0.3.14.18"
usb_service = section(usb, "Service")
assert usb_service.get("servicetype") == "1"
assert usb_service.get("starttype") == "3"
assert usb_service.get("bootflags") == "0x80"
assert usb_service.get("dependencies") == "ucx01000"

assert r"URS\HANA67B3&HOST" in usb_urs and not has_id(usb_urs, "HANA67AC")
assert section(usb_urs, "Version").get("driverver") == section(usb, "Version").get("driverver")
urs_service = section(usb_urs, "Service")
assert urs_service.get("starttype") == "3" and urs_service.get("dependencies") == "ucx01000"
assert "bootflags" not in urs_service

assert has_id(usb_connector, "HANA67B2") and not has_id(usb_connector, "HANA67AC")
assert section(usb_connector, "Version").get("class") == "UCM"
assert section(usb_connector, "Version").get("driverver") == "12/21/2026,0.1.0.10"
connector_service = section(usb_connector, "Service")
assert connector_service.get("starttype") == "3"
assert connector_service.get("dependencies") == "UcmCx0101"
assert "bootflags" not in connector_service

assert has_id(i2c, "HANA6789")
assert section(i2c, "Version").get("driverver") == "12/21/2026,0.1.4.7"
i2c_service = section(i2c, "Service")
assert i2c_service.get("servicetype") == "1"
assert i2c_service.get("starttype") == "3"
assert i2c_service.get("bootflags") == "0x80"

print("Windows storage/WinPE INF boot settings passed")
