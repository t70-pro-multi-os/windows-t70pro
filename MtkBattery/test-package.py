#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the ACPI node, the INF and the battery miniport agree."""
from pathlib import Path
import re

battery = Path(__file__).resolve().parent
root = battery.parents[1]
inf = (battery / 'MtkBattery.inf').read_text()
driver = (battery / 'Driver.c').read_text()
charger = (battery / 'Charger.c').read_text()
# The ACPI tree is a submodule; a worktree may keep it next to Mu-Silicium.
dsdt = next(path for path in (
    root / 'Silicium-ACPI/Platforms/Teclast/t70pro/DSDT.asl',
    root.parent / 'Silicium-ACPI/Platforms/Teclast/t70pro/DSDT.asl') if path.is_file())
asl = dsdt.read_text()


def device(name):
    match = re.search(r'\n(\s*)Device\s*\(' + name + r'\)\s*\n\1\{(.*?)\n\1\}', asl, re.S)
    if match is None:
        raise SystemExit(f'{name} not found in {dsdt}')
    return match.group(2)


bat0 = device('BAT0')
usb0 = device('USB0')
resources = re.search(r'Name\s*\(_CRS,\s*ResourceTemplate\s*\(\)\s*\{(.*?)\}\)', bat0, re.S)
charger_owner = resources is not None
checks = {
    # The stock charger-cooler works by fixed steps of the board thermistor:
    # the charger reads it, no thermal zone scales the charge.
    'board_thermistor': re.search(r'Name\s*\(_TZD,\s*Package\s*\(\)\s*\{[^}]*BAT0', asl) is None and
        'GUID_THERMAL_COOLING_INTERFACE' not in charger and 'GUID_DEVINTERFACE_MTK_NTC' in driver,
    'exclusive_charger_owner': charger_owner and 'HANA679B' not in inf.upper() and '_CID' not in bat0,
    'battery_setup_class': 'Class=Battery' in inf and
        'ClassGuid={72631E54-78A4-11D0-BCF7-00AA00B7B32A}' in inf,
    'acpi_hid_binding': 'ACPI\\HANA67AE' in inf and
        re.search(r'Name\s*\(_HID,\s*"HANA67AE"\)', bat0) is not None,
    'device_present_method': re.search(
        r'Method\s*\(_STA,\s*0,\s*NotSerialized\)\s*\{\s*Return\s*\(0x0F\)', bat0) is not None,
    'kmdf_version': 'KmdfLibraryVersion=1.33' in inf.replace(' ', ''),
    'battery_class_lifecycle': all(name in driver for name in (
        'BatteryClassInitializeDevice', 'BatteryClassUnload',
        'BatteryClassIoctl', 'BatteryClassSystemControl')) and
        'Info.CycleCount = State->CycleCount;' in driver,
    'wdm_preprocess_paths': all(name in driver for name in (
        'BatteryPreprocessDeviceControl', 'BatteryPreprocessSystemControl')),
    'registry_values': all(name in driver for name in (
        'MtkBatteryDiag', 'MtkBatteryDischarged', 'MtkBatteryCharge')),
    'charger_interface': 'GUID_MTK_CHARGER_INTERFACE' in charger and
        'GUID_DEVINTERFACE_MTK_CHARGER' in charger and 'WdfDeviceAddQueryInterface' in charger,
}
if charger_owner:
    body = resources.group(1)
    order = re.findall(r'(I2cSerialBusV2|GpioIo)\s*\(([^)]*)\)\s*(?:\{\s*(\d+)\s*\})?', body)
    checks['charger_resources'] = (
        len(order) == 3 and order[0][0] == 'I2cSerialBusV2' and
        re.match(r'\s*0x6A,', order[0][1]) is not None and 'Shared' in order[0][1] and
        '\\\\_SB.I2C6' in order[0][1] and
        [entry[2] for entry in order[1:]] == ['48', '86'] and
        all(entry[0] == 'GpioIo' and entry[1].lstrip().startswith('Exclusive') and
            'IoRestrictionNoneAndPreserve' in entry[1] and '\\\\_SB.GPO0' in entry[1]
            for entry in order[1:]))
    checks['charger_dependencies'] = re.search(
        r'Name\s*\(_DEP,\s*Package\s*\(\)\s*\{\s*\\_SB\.I2C6,\s*\\_SB\.GPO0\s*\}\)', bat0) is not None
    checks['charger_pin_sample'] = 'Method (CPIN, 0, Serialized)' in bat0 and \
        'Method (CPIS, 0, NotSerialized)' in bat0
    # One owner for the charger, its pins and the boost.
    checks['usb_releases_charger'] = re.search(r'GpioIo[^{]*\{\s*(48|86)\s*\}', usb0) is None and \
        re.search(r'I2cSerialBusV2\s*\(\s*0x6A', usb0) is None
failed = [name for name, passed in checks.items() if not passed]
if failed:
    raise SystemExit('battery package binding failed: ' + ', '.join(failed))
print('MtkBattery package bindings passed: ' + ', '.join(checks) +
      ('' if charger_owner else ' (BAT0 has no charger resources: gauge only)'))
