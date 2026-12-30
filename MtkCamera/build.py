#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Test the camera cores and link the unsigned ARM64 camera hub driver.

Host tests (ASan/UBSan): the software ISP, the SoC raw capture path, the
sensor sequencer against the stock-derived tables, the hub core, and that
the sensor tables regenerate unchanged. Then MtkCameraHub.sys is compiled
and linked against the pinned WDK as a KMDF 1.33 driver, its PE flags and
framework bind information are checked, and with --output-dir the package
goes to <output-dir>/MtkCameraHub. When Capture/build.py exists, the
capture driver is built into <output-dir>/MtkCamera the same way.
"""
import argparse
import configparser
import json
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

sys.dont_write_bytecode = True
import wdk  # noqa: E402

CAMERA = wdk.CAMERA
SENSORS = CAMERA / "Sensors"
HUB = CAMERA / "Hub"
HUB_SOURCES = [HUB / "Driver.c", CAMERA / "CameraHubCore.c", CAMERA / "CameraSoc.c",
               CAMERA / "CameraSensor.c", SENSORS / "MtkSensorTables.c"]
HUB_INF = HUB / "MtkCameraHub.inf"
HUB_IDS = (r"ACPI\HANA67AB", r"ACPI\HANA67AF")
DECODER = wdk.ROOT / "Platforms/Teclast/t70proPkg/Tools/decode-camera-diag.py"


def check_inf():
    inf = configparser.ConfigParser(allow_no_value=True, interpolation=None)
    inf.optionxform = str
    inf.read(HUB_INF)
    if (inf["Version"]["Class"] != "System"
            or inf["Version"]["DriverVer"] != "12/30/2026,0.2.0.0"
            or dict(inf["Manufacturer"]) != {"%Provider%": "Models,NTarm64.10.0...26100"}
            or dict(inf["Models.NTarm64.10.0...26100"]) != {
                "%Description%": f"Install,{HUB_IDS[0]}", "%Aux.Description%": f"Install,{HUB_IDS[1]}"}
            or set(inf["SourceDisksFiles"]) != {"MtkCameraHub.sys"}
            or inf["Install.NT.Wdf"]["KmdfService"] != "MtkCameraHub,Wdf"
            or inf["Wdf"]["KmdfLibraryVersion"] != "1.33"):
        raise SystemExit("MtkCameraHub.inf does not match the package")


def host_tests(work):
    results = {}
    results["isp"] = wdk.host_test(work, "isp-test", [CAMERA / "CameraIspTest.c", CAMERA / "CameraIsp.c",
                                                    CAMERA / "CameraSensor.c", SENSORS / "MtkSensorTables.c"])
    results["soc"] = wdk.host_test(work, "soc-test", [CAMERA / "CameraSocTest.c", CAMERA / "CameraSoc.c"])
    results["sensor"] = wdk.host_test(work, "sensor-test", [CAMERA / "CameraSensorTest.c", CAMERA / "CameraSensor.c",
                                                            SENSORS / "MtkSensorTables.c"])
    results["hub"] = wdk.host_test(work, "hub-test", [CAMERA / "CameraHubTest.c", CAMERA / "CameraHubCore.c",
                                                      CAMERA / "CameraSoc.c", CAMERA / "CameraSensor.c",
                                                      SENSORS / "MtkSensorTables.c"])
    # The KMDF glue against framework, Resource Hub and SPM lease stand-ins.
    results["hub_driver"] = wdk.host_test(work, "hub-driver-test", [HUB / "Tests/HubDriverTest.c", *HUB_SOURCES[1:]],
                                          include=[HUB / "Tests/include"], flags=["-Wno-multichar"])
    # The generated sensor parameters must match their generator.
    regenerated = Path(work) / "sensor-info"
    regenerated.mkdir()
    for name in ("sensors.json", "power_sequences.json"):
        shutil.copyfile(SENSORS / name, regenerated / name)
    output = wdk.run(sys.executable, "-I", SENSORS / "gen_sensor_info.py", regenerated)
    if output.encode() != (SENSORS / "SensorInfo.h").read_bytes():
        raise SystemExit("Sensors/SensorInfo.h differs from gen_sensor_info.py output")
    results["sensor_info"] = "SensorInfo.h regenerates unchanged"
    results["diag_decoder"] = check_decoder(work)
    return results


def check_decoder(work):
    """decode-camera-diag.py must read every field where HubDiag.h puts it."""
    lines = wdk.host_test(work, "diag-test", [HUB / "HubDiagTest.c"]).splitlines()
    record, expected = lines[0], dict(line.split() for line in lines[1:])
    decoded = json.loads(wdk.run(sys.executable, "-I", DECODER, "--json", record))
    for path, value in expected.items():
        field = decoded
        for part in path.split("."):
            field = field[int(part)] if part.isdigit() else field[part]
        if field != int(value):
            raise SystemExit(f"decode-camera-diag.py: {path} is {field}, expected {value}")
    events = decoded["Events"]
    if len(events) != 16 or events[0]["Index"] != 5 or events[0]["Ms"] != 1005 or events[-1]["Ms"] != 1004:
        raise SystemExit("decode-camera-diag.py: event ring order")
    report = wdk.run(sys.executable, "-I", DECODER, record)
    if "MtkCameraHub record" not in report or "events (21 logged, last 16)" not in report:
        raise SystemExit("decode-camera-diag.py: report")
    interrupted = bytearray.fromhex(record)
    struct.pack_into('<I4B2I', interrupted, 0x130 + 4*16, 1004, 13, 0, 9, 1, 0xC00000B5, 1 << 16)
    recovery = wdk.run(sys.executable, '-I', DECODER, interrupted.hex())
    if 'FirstFrame' not in recovery or 'retry 0x00010000 IMGO_ERR' not in recovery:
        raise SystemExit('decode-camera-diag.py: CAMSV output retry')
    struct.pack_into('<I4B2I', interrupted, 0x130 + 4*16, 1004, 18, 0, 9, 0, 0xC00000B5, 1)
    timeline = wdk.run(sys.executable, '-I', DECODER, interrupted.hex())
    if 'dma-timeline' not in timeline or 'attempt 1, interrupt FIFO overflow' not in timeline:
        raise SystemExit('decode-camera-diag.py: interrupted DMA timeline')
    struct.pack_into('<I4B2I', interrupted, 0x130 + 4*16, 1004, 19, 0, 9, 0x12, 0xC00000B5, 0x00020002)
    startup = wdk.run(sys.executable, '-I', DECODER, interrupted.hex())
    if 'attempt 2, after first address, submitted 2, retired 0, queued 2, dropped 0' not in startup:
        raise SystemExit('decode-camera-diag.py: initial FBC submission')
    legacy = bytearray.fromhex(record)[:0x230]
    struct.pack_into("<II", legacy, 4, 1, len(legacy))
    previous = json.loads(wdk.run(sys.executable, "-I", DECODER, "--json", legacy.hex()))
    if previous["Slots"] != decoded["Slots"][:2] or previous["Events"] != events:
        raise SystemExit("decode-camera-diag.py: legacy record")
    fields = [0] * 20
    fields[0] = 0x5608
    legacy_frame = struct.pack("<Qq20I4i3I4x", 1, 0, *fields, 512, 0, 256, 0, 1200, 1200, 0)
    for version, frame in ((1, legacy_frame), (2, legacy_frame + struct.pack("<4i", 2048, 0, 1024, 0))):
        report = struct.pack("<4I", 0x31444C4D, version, 16 + 6 * len(frame), 3) + frame * 6
        decoded = json.loads(wdk.run(sys.executable, "-I", DECODER, "--json", "--raw-luma", report.hex()))
        sample = decoded["Frames"][0]
        if sample["RawAmplitude"] != 2 or sample["LumaAmplitude"] != 1:
            raise SystemExit("decode-camera-diag.py: original 20-position coefficients")
        if version == 2 and (sample["Raw10Amplitude"] != 8 or sample["Luma10Amplitude"] != 4):
            raise SystemExit("decode-camera-diag.py: 10-position coefficients")
    return f"{len(expected)} record fields, the event ring, legacy hub records and both RAW/luma layouts decode"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output-dir", type=Path, help="new directory for the unsigned driver packages")
    args = parser.parse_args()
    if args.output_dir and args.output_dir.exists():
        parser.error("output directory must not exist")
    check_inf()
    with tempfile.TemporaryDirectory(prefix="woa-camera-") as temporary:
        work = Path(temporary)
        tests = host_tests(work)
        for name, line in tests.items():
            print(f"{name}: {line}")
        wdk.run(sys.executable, wdk.WINDOWS / "test-kmdf-bind.py")
        package = work / "MtkCameraHub"
        package.mkdir()
        objects = wdk.compile_kernel(work, HUB_SOURCES, extra=["/I" + str(HUB)])
        image = package / "MtkCameraHub.sys"
        link_map = wdk.link_driver(work, objects, image, kmdf=True)
        report = wdk.verify_image(image, link_map, kmdf=True, required_imports=(
            "WdfVersionBind", "IoOpenDeviceRegistryKey", "ZwSetValueKey", "MmAllocateContiguousMemorySpecifyCache",
            "MmMapIoSpaceEx", "MmGetPhysicalMemoryRanges", "IoGetDeviceInterfaces", "KeStallExecutionProcessor"))
        if "ZwFlushKey" in report["imports"]:
            raise SystemExit("MtkCameraHub.sys must leave disk persistence to the registry")
        shutil.copyfile(HUB_INF, package / HUB_INF.name)
        report.update({
            "hardware_id": HUB_IDS[0],
            "hardware_ids": HUB_IDS,
            "status": "ARM64 KMDF linked, unsigned",
            "files_sha256": {path.name: wdk.sha256(path) for path in sorted(package.iterdir())},
            "host_tests": tests,
        })
        (package / "verification.json").write_text(json.dumps(report, indent=2) + "\n")
        print(f"MtkCameraHub.sys {image.stat().st_size} bytes, sha256 {wdk.sha256(image)}")
        capture = CAMERA / "Capture" / "build.py"
        if args.output_dir:
            args.output_dir.mkdir(parents=True)
            shutil.copytree(package, args.output_dir / "MtkCameraHub")
            if capture.exists():
                wdk.run(sys.executable, capture, "--output-dir", args.output_dir / "MtkCamera")
        elif capture.exists():
            wdk.run(sys.executable, capture)


if __name__ == "__main__":
    main()
