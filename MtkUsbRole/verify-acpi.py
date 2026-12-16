#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Verify the T70 default and full-Windows URS ACPI profiles with ACPICA."""
import argparse
import hashlib
import json
import re
import struct
import subprocess
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
PARENT = r"\_SB.URS0"
LEGACY = r"\_SB.USB0"
AUTO_REGION = b"\x5b\x80UBHO\x00\x0c\xf0\xf8\xf7\x43\x0a\x04"
AUTO_URS = 0x31535255


def run(*args):
    result = subprocess.run([str(a) for a in args], capture_output=True, text=True)
    output = result.stdout + result.stderr
    if result.returncode:
        raise RuntimeError(f"{args[0]} exited {result.returncode}\n{output}")
    return output


def compile_table(source, dest, *options):
    run("iasl", *options, "-p", dest, source)
    table = dest.with_suffix(".aml")
    data = table.read_bytes()
    assert sum(data) % 256 == 0, table
    return table


def evaluate(tables, commands, executable="acpiexec"):
    output = run(executable, "-b", ";".join(f"evaluate {c}" for c in commands), *tables)
    assert not re.search(r"\bAE_[A-Z_]+\b", output), output
    parts = re.split(r"(?m)^Evaluating (\\[A-Z0-9_.]+)[ \t]*$", output)
    assert parts[1::2] == [c.split(" ", 1)[0] for c in commands], output
    return parts[2::2]


def integer(result):
    values = re.findall(r"\[Integer\] = ([0-9A-F]+)", result)
    assert len(values) == 1, result
    return int(values[0], 16)


def resource_bytes(result):
    lines = re.findall(r"\b[0-9A-F]{4}: ((?:[0-9A-F]{2} ?)+)", result)
    assert lines, result
    return bytes.fromhex("".join(lines))


def descriptors(data):
    entries = []
    pos = 0
    while data[pos] != 0x79:
        tag, length = struct.unpack_from("<BH", data, pos)
        payload = data[pos + 3:pos + 3 + length]
        assert len(payload) == length
        entries.append((tag, payload))
        pos += 3 + length
    assert data[pos:] == b"\x79\x00"
    return entries


def memory(base, length, writable):
    return 0x86, struct.pack("<BII", writable, base, length)


def gpio_pin(entry):
    tag, data = entry
    assert tag == 0x8C
    revision, kind, general, io, pull, drive, debounce, pins, idx, name, vendor, size = \
        struct.unpack_from("<BBHHBHHHBHHH", data)
    assert (revision, kind, general, io, pull, drive, debounce, idx, size) == (1, 1, 1, 3, 0, 0, 0, 0, 0)
    assert name - pins == 2 and data[name - 3:vendor - 3] == b"\\_SB.GPO0\0"
    return struct.unpack_from("<H", data, pins - 3)[0]


def pin_byte(direction, pad, mode, pin, shift):
    return (((mode >> shift) & 15) << 4) | (((direction >> pin) & 1) << 1) | ((pad >> pin) & 1)


PROFILE_COMMANDS = [
    LEGACY + "._STA", LEGACY + "._CRS", r"\_SB.TCPC._STA", PARENT + "._STA",
    PARENT + "._CRS", PARENT + ".HST0._ADR", PARENT + ".HST0._CRS",
    PARENT + ".UFN0._ADR", PARENT + ".UFN0._CRS", r"\_SB.TCPC._CRS",
]


def verify_urs_resources(enabled):
    assert integer(enabled[0]) == 0 and descriptors(resource_bytes(enabled[1])) == []
    assert integer(enabled[2]) == integer(enabled[3]) == 15
    parent = descriptors(resource_bytes(enabled[4]))
    assert parent[:2] == [memory(0x11200000, 0x10000, 1), memory(0x11F40000, 0x700, 1)]
    assert [gpio_pin(entry) for entry in parent[2:]] == [99, 4, 104]
    irq = (0x89, struct.pack("<BBI", 1, 1, 160))
    assert descriptors(resource_bytes(enabled[6])) == [memory(0x43F7F100, 0x40, 0), irq]
    assert descriptors(resource_bytes(enabled[8])) == [irq]
    assert integer(enabled[5]) == 0 and integer(enabled[7]) == 1
    tcpc = descriptors(resource_bytes(enabled[9]))
    assert len(tcpc) == 1 and tcpc[0][0] == 0x8E
    bus = tcpc[0][1]
    assert bus[3] == 2 and struct.unpack_from("<IH", bus, 9) == (400000, 0x4E)
    assert bus[15:] == b"\\_SB.I2C6\0"


def verify_active_profile(active, executable="acpiexec"):
    verify_urs_resources(evaluate([active], PROFILE_COMMANDS, executable))
    missing = run(executable, "-b", r"evaluate \_SB.USB0.MTCV", active)
    assert "AE_NOT_FOUND" in missing, missing


def verify_auto_profile(auto, executable="acpiexec", iasl="iasl"):
    assert AUTO_REGION in auto.read_bytes(), auto
    with tempfile.TemporaryDirectory(prefix="t70-usb-auto-") as temp:
        root = Path(temp)
        mock = root / "UsbProfileTest.asl"
        mock.write_text(r"""
DefinitionBlock ("", "SSDT", 2, "TECLST", "UROTEST", 1)
{
    External (\_SB.USBP, FieldUnitObj)
    Method (\_SB.USET, 1, Serialized) {
        Store (Arg0, \_SB.USBP)
        Return (\_SB.USBP)
    }
}
""")
        run(iasl, "-p", root/"UsbProfileTest", mock)
        tables = [auto, root/"UsbProfileTest.aml"]
        reset = r"\_SB.USET 0"
        select = fr"\_SB.USET 0x{AUTO_URS:x}"
        before = evaluate(tables, [reset, *PROFILE_COMMANDS], executable)[1:]
        after = evaluate(tables, [select, *PROFILE_COMMANDS, LEGACY + ".MTCV"], executable)[1:]
        corrupt = evaluate(tables, [r"\_SB.USET 1", *PROFILE_COMMANDS], executable)[1:]
        retry = evaluate(tables, [select, reset, *PROFILE_COMMANDS], executable)[2:]
    def snapshot(results):
        return tuple(integer(value) if index in (0, 2, 3, 5, 7) else resource_bytes(value)
                     for index, value in enumerate(results))
    assert snapshot(before) == snapshot(corrupt) == snapshot(retry)
    assert [integer(before[index]) for index in (0, 2, 3)] == [15, 0, 0]
    assert descriptors(resource_bytes(before[1]))[:3] == [
        memory(0x11200000, 0x10000, 1),
        memory(0x43F7F100, 0x40, 0),
        memory(0x11F40000, 0x700, 1),
    ]
    for index in (4, 6, 8, 9):
        assert descriptors(resource_bytes(before[index])) == []
    verify_urs_resources(after[:-1])
    assert integer(after[-1]) == 0
    return resource_bytes(before[1])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output-dir", type=Path, required=True)
    args = parser.parse_args()
    out = args.output_dir.resolve()
    out.mkdir(parents=True, exist_ok=False)
    source = ROOT / "Silicium-ACPI/Platforms/Teclast/t70pro/DSDT.asl"
    dsdt = compile_table(source, out / "DSDT")
    active = compile_table(source, out / "DSDT-Urs", "-D", "T70_WINDOWS_URS")
    auto = compile_table(source, out / "DSDT-UsbAuto", "-D", "T70_WINDOWS_URS_AUTO")
    dry = compile_table(HERE / "T70-Urs-Dry.asl", out / "T70-Urs-Dry")
    legacy_mock = compile_table(ROOT / "Platforms/Teclast/t70proPkg/Tests/MusbAcpiTest.asl", out / "LegacyTest")
    field_names = ["RD00", "RD03", "RI00", "RI03", "RM00", "RM01", "RM12", "RM13"]
    externals = [f"External ({PARENT}, DeviceObj)"]
    externals.extend(f"External ({PARENT}.{name}, FieldUnitObj)" for name in field_names)
    data = []
    for method, names in (("GSET", field_names[:4]), ("MSET", field_names[4:])):
        writes = " ".join(f"Store (Arg{i}, {PARENT}.{name})" for i, name in enumerate(names))
        data.append(f"Method ({method}, 4, Serialized) {{ {writes} }}")
    mock = out / "RoleTest.asl"
    mock.write_text("\n".join(['DefinitionBlock ("", "SSDT", 2, "TECLST", "URSTEST", 1) {',
                               *externals, "Scope (\\_SB.URS0) {", *data, "}", "}"]) + "\n")
    registers = compile_table(mock, out / "RoleTest")
    snapshot = [LEGACY + "._STA", LEGACY + "._CRS"]
    baseline = evaluate([dsdt], snapshot)
    inspected = evaluate([dsdt, dry], snapshot + [
        r"\_SB.TCPC._STA", PARENT + "._STA", PARENT + "._CRS",
        PARENT + ".HST0._ADR", PARENT + ".HST0._CRS",
        PARENT + ".UFN0._ADR", PARENT + ".UFN0._CRS"])
    assert integer(baseline[0]) == integer(inspected[0]) == 15
    assert resource_bytes(baseline[1]) == resource_bytes(inspected[1])
    assert integer(inspected[2]) == integer(inspected[3]) == 0
    parent = descriptors(resource_bytes(inspected[4]))
    assert parent[:2] == [memory(0x11200000, 0x10000, 1), memory(0x11F40000, 0x700, 1)]
    gpio = [gpio_pin(entry) for entry in parent[2:]]
    assert gpio == [99, 4, 104]
    irq = (0x89, struct.pack("<BBI", 1, 1, 160))
    assert integer(inspected[5]) == 0 and integer(inspected[7]) == 1
    assert descriptors(resource_bytes(inspected[6])) == [memory(0x43F7F100, 0x40, 0), irq]
    assert descriptors(resource_bytes(inspected[8])) == [irq]

    verify_active_profile(active)
    assert verify_auto_profile(auto) == resource_bytes(baseline[1])

    vectors = [
        ((0x10, 0x108, 0x400, 0), (0, 0, 0, 0)),
        ((0x10, 0x108, 0x10, 0x108), (0, 0, 0, 0)),
        ((0x10, 0x100, 0x410, 0x100), (0x20000, 0x300, 0x4000, 5)),
        ((0, 0, 0, 0), (0, 0, 0, 0)),
        ((0xFFFFFBFF, 0xFFFFFFFF, 0xFFFFFBFF, 0xFFFFFFFF), (0xFFF0FFFF, 0xFFFFF0FF, 0xFFFF0FFF, 0xFFFFFFF0)),
    ]
    routes = []
    for (dir0, dir3, pad0, pad3), (mode0, mode1, mode12, mode13) in vectors:
        commands = [
            PARENT + ".GSET " + " ".join(map(hex, (dir0, dir3, pad0, pad3))),
            PARENT + ".MSET " + " ".join(map(hex, (mode0, mode1, mode12, mode13))),
            PARENT + ".RSTA",
        ]
        expect = pin_byte(dir0, pad0, mode1, 10, 8) | (pin_byte(dir3, pad3, mode12, 3, 12) << 8)
        expect |= (pin_byte(dir0, pad0, mode0, 4, 16) << 16) | (pin_byte(dir3, pad3, mode13, 8, 0) << 24)
        for tables in ([dsdt, dry, registers], [active, registers]):
            actual = integer(evaluate(tables, commands)[-1])
            assert actual == expect, (commands, hex(actual), hex(expect))
        routes.append(hex(expect))

    commands = [
        r"\_SB.MINI", PARENT + ".MHRD", PARENT + ".HST0.MHRD",
        r"\_SB.MLIV 0x01000000 0 0x980000 5 0xff800001 0x180000 1",
        LEGACY + ".MCLK", PARENT + ".MCLK", PARENT + ".HST0.MCLK",
        PARENT + ".MGON 0x1000007e", PARENT + ".HST0.MGON 0x1000007e",
    ]
    for tables in ([dsdt, dry, legacy_mock], [active, legacy_mock]):
        values = evaluate(tables, commands)
        assert [integer(values[i]) for i in (1, 2, 4, 5, 6, 7, 8)] == [1, 1, *([0x1000007E] * 5)]
    report = {"status": "pass", "legacy_crs_unchanged": True,
              "fixture_sta": {"HANA67B2": 0, "HANA67B3": 0},
              "full_windows_sta": {"HANA67AC": 0, "HANA67B2": 15, "HANA67B3": 15},
              "full_windows_tcpc_connection": "exclusive I2C6 0x4E at 400 kHz",
              "full_windows_dsdt_sha256": hashlib.sha256(active.read_bytes()).hexdigest(),
              "automatic_profile_dsdt_sha256": hashlib.sha256(auto.read_bytes()).hexdigest(),
              "automatic_profile_cases": ["legacy", "URS", "invalid flag", "retry to legacy"],
              "role_gpios": gpio, "exclusive_child_irq": 160,
              "route_samples": routes, "clock_and_handoff_methods": "matched legacy",
              "fixture_sha256": hashlib.sha256(dry.read_bytes()).hexdigest()}
    (out / "verification.json").write_text(json.dumps(report, indent=2) + "\n")
    print(f"T70 URS default and full-Windows ACPI passed {len(routes)} route samples and clock, handoff, IRQ and GPIO checks")


if __name__ == "__main__":
    main()
