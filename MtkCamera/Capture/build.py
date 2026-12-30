#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Test the capture core and link the unsigned ARM64 camera capture driver.

The capture core runs under ASan/UBSan against an emulated camera hub.
Then MtkCamera.sys (AVStream, WDM) is compiled with the software ISP and
linked against ks.lib and ksguid.lib from the pinned WDK, its PE flags and
imports are checked, and the INF is checked against the package. With
--output-dir (a new directory) the package and verification.json with
SHA-256 sums go there.
"""
import argparse
import configparser
import json
import shutil
import sys
import tempfile
from pathlib import Path

sys.dont_write_bytecode = True
CAPTURE = Path(__file__).resolve().parent
sys.path.insert(0, str(CAPTURE.parent))
import wdk  # noqa: E402

INF = CAPTURE / "MtkCamera.inf"
DRIVER_SOURCES = [CAPTURE / "Driver.c", CAPTURE / "Filter.c", CAPTURE / "CaptureCore.c", wdk.CAMERA / "CameraIsp.c"]
TEST_SOURCES = [CAPTURE / "CaptureCoreTest.c", CAPTURE / "CaptureCore.c", wdk.CAMERA / "CameraIsp.c"]
ISP_TEST_SOURCES = [wdk.CAMERA / "CameraIspTest.c", wdk.CAMERA / "CameraIsp.c",
                    wdk.CAMERA / "CameraSensor.c", wdk.CAMERA / "Sensors/MtkSensorTables.c"]
HARDWARE_IDS = {
    "Rear": r"ACPI\HANA67A9",
    "Front": r"ACPI\HANA67AA",
    "AuxRear": r"ACPI\HANA67B1",
}
CATEGORIES = {
    "KSCATEGORY_CAPTURE": "{65E8773D-8F56-11D0-A3B9-00A0C9223196}",
    "KSCATEGORY_VIDEO": "{6994AD05-93EF-11D0-A3CC-00A0C9223196}",
    "KSCATEGORY_VIDEO_CAMERA": "{E5323777-F976-4f5b-9B55-B94699C46E44}",
}
PROXY_CLSID = "{17CCA71B-ECD7-11D0-B908-00A0C9223196}"
REQUIRED_IMPORTS = (
    "KsInitializeDriver", "KsCreateFilterFactory", "KsFilterFactorySetDeviceClassesState",
    "KsPinGetLeadingEdgeStreamPointer", "KsStreamPointerClone", "KsStreamPointerAdvance",
    "KsStreamPointerDelete", "KsStreamPointerGetMdl", "KsPinAttemptProcessing",
    "KsPinGetReferenceClockInterface", "IoRegisterPlugPlayNotification", "IoGetDeviceInterfaces",
    "IoGetDeviceObjectPointer", "IoBuildSynchronousFsdRequest", "MmMapLockedPagesSpecifyCache",
    "PsCreateSystemThread", "KeQueryPerformanceCounter",
)


def check_inf():
    """The INF must install all three slots as cameras with the KS proxy."""
    text = INF.read_text()
    inf = configparser.ConfigParser(allow_no_value=True, interpolation=None, strict=False)
    inf.optionxform = str
    inf.read_string(text)
    version = inf["Version"]
    models = inf["Models.NTarm64.10.0...26100"]
    strings = {key: value.strip('"') for key, value in inf["Strings"].items()}
    ok = (version["Class"] == "Camera"
          and version["ClassGuid"].lower() == "{ca3e7ab9-b4c3-4ae6-8251-579ef933890f}"
          and version["DriverVer"] == "12/30/2026,0.1.0.10"
          and version["CatalogFile"] == "MtkCamera.cat"
          and set(inf["SourceDisksFiles"]) == {"MtkCamera.sys"}
          and inf["DestinationDirs"]["DriverCopy"] == "13"
          and inf["Service"]["ServiceBinary"] == r"%13%\MtkCamera.sys"
          and strings["Proxy.CLSID"] == PROXY_CLSID
          and all(strings[name] == guid for name, guid in CATEGORIES.items())
          and "Wdf" not in "".join(inf.sections()))
    for slot, hardware_id in HARDWARE_IDS.items():
        ok = ok and models[f"%{slot}.Description%"] == f"{slot},{hardware_id}"
        install = inf[f"{slot}.NT"]
        ok = ok and (install["Include"] == "ks.inf,kscaptur.inf"
                     and install["Needs"] == "KS.Registration,KSCAPTUR.Registration.NT"
                     and install["CopyFiles"] == "DriverCopy"
                     and inf[f"{slot}.NT.Services"]["AddService"] == "MtkCamera,0x00000002,Service")
        # configparser keeps one AddInterface per section; read them all.
        section = text.split(f"[{slot}.NT.Interfaces]\n", 1)[1].split("\n[", 1)[0].splitlines()
        wanted = {f'AddInterface=%{name}%,"GLOBAL",{slot}.Interface' for name in CATEGORIES}
        ok = ok and set(section) == wanted
        reg = text.split(f"[{slot}.Interface.AddReg]\n", 1)[1].split("\n[", 1)[0].splitlines()
        wanted_reg = {"HKR,,CLSID,,%Proxy.CLSID%", f"HKR,,FriendlyName,,%{slot}.FriendlyName%"}
        wanted_reg.add("HKR,,FSSensorOrientation,0x00010001,0")
        ok = ok and set(reg) == wanted_reg
    if not ok:
        raise SystemExit("MtkCamera.inf does not match the package")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output-dir", type=Path, help="new directory for the unsigned driver package")
    args = parser.parse_args()
    if args.output_dir and args.output_dir.exists():
        parser.error("output directory must not exist")
    check_inf()
    with tempfile.TemporaryDirectory(prefix="woa-camera-capture-") as temporary:
        work = Path(temporary)
        capture_test = wdk.host_test(work, "capture-test", TEST_SOURCES, include=[CAPTURE])
        isp_test = wdk.host_test(work, "camera-isp-test", ISP_TEST_SOURCES)
        print(f"capture: {capture_test}")
        print(f"camera ISP: {isp_test}")
        package = work / "MtkCamera"
        package.mkdir()
        objects = wdk.compile_kernel(work, DRIVER_SOURCES, extra=["/I" + str(CAPTURE)])
        image = package / "MtkCamera.sys"
        link_map = wdk.link_driver(work, objects, image, kmdf=False,
                                   libraries=[wdk.KM / "ks.lib", wdk.KM / "ksguid.lib"])
        report = wdk.verify_image(image, link_map, kmdf=False, required_imports=REQUIRED_IMPORTS)
        if any(name.startswith("Wdf") for name in report["imports"]):
            raise SystemExit("MtkCamera.sys must not bind to KMDF")
        shutil.copyfile(INF, package / INF.name)
        report.update({
            "hardware_ids": sorted(HARDWARE_IDS.values()),
            "status": "ARM64 AVStream (WDM) linked, unsigned",
            "files_sha256": {path.name: wdk.sha256(path) for path in sorted(package.iterdir())},
            "files_bytes": {path.name: path.stat().st_size for path in sorted(package.iterdir())},
            "host_tests": {"capture": capture_test, "camera_isp": isp_test},
        })
        (package / "verification.json").write_text(json.dumps(report, indent=2) + "\n")
        print(f"MtkCamera.sys {image.stat().st_size} bytes, sha256 {wdk.sha256(image)}")
        if args.output_dir:
            shutil.copytree(package, args.output_dir)


if __name__ == "__main__":
    main()
