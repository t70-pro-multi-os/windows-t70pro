#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host tests of the MtkWlan station core against an emulated CONN/WFDMA and
firmware and of the front end above it, and an ARM64 kernel-mode compile of
every core source with the WDK. No device, packaging or installation."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
WINDOWS = HERE.parent
ROOT = WINDOWS.parent
CORE = sorted((HERE / "Core").glob("*.c"))
TESTS = HERE / "Tests"
TOOLCHAIN = WINDOWS / "Toolchain"
WDK = TOOLCHAIN / "microsoft.windows.wdk.arm64/c"
SDK = TOOLCHAIN / "microsoft.windows.sdk.cpp/c"
VERSION = "10.0.26100.0"
KMDF_INCLUDE = WDK / "Include/wdf/kmdf/1.33"
STOCK = ROOT.parent / "analysis/stock-binaries/vendor_a_firmware"


def run(*command):
    subprocess.run([str(arg) for arg in command], check=True)


def host_test(work, name, sources, *arguments, compiler=os.environ.get("CC", "cc"), flags=()):
    binary = work / name
    run(compiler, "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        "-I", HERE, "-I", HERE / "Core", "-I", TESTS, *flags, *sources, "-o", binary)
    run(binary, *arguments)


def host_tests(work, images, firmware_only):
    model = [TESTS / "ConnModel.c", TESTS / "ModelRom.c"]
    if firmware_only:
        host_test(work, "firmware", [*firmware_sources(), *model, TESTS / "FirmwareDownloadTest.c"], *images)
        return
    host_test(work, "core", [*CORE, *model, TESTS / "ModelRam.c", TESTS / "WlanCoreTest.c"], *images)
    host_test(work, "front", [HERE / "Front.c", TESTS / "FrontRecoveryTest.c"])
    host_test(work, "reserved", [HERE / "ReservedMemory.c", TESTS / "ReservedMemoryTest.c"])
    # The WDK's own WDI structures; Tests/Wdk supplies the types below them.
    wdk = [WDK / f"Include/{VERSION}/km/wlan/2.0", WDK / f"Include/{VERSION}/km",
           WDK / f"Include/{VERSION}/shared", SDK / f"Include/{VERSION}/shared"]
    host_test(work, "station", [HERE / "Station.c", HERE / "DataFrame.c", TESTS / "StationTest.c"], compiler="clang",
              flags=["-fms-extensions", "-DWIFICX_TEMPORARY_REMOVED_FOR_USERMODE", "-I", TESTS / "Wdk",
                     *[part for folder in wdk for part in ("-isystem", folder)]])


def driver_policy_test():
    driver = (HERE / "Driver.c").read_text()
    device = (HERE / "Device.h").read_text()
    if any(name in driver for name in ("WlanRecordTimer", "MtkWlanCoreAcquire(", "MtkWlanCoreRelease(")):
        raise ValueError("Driver.c must not poll firmware ownership from the D0 datapath or run a diagnostic timer")
    if "RecordTimer" in device or "WLAN_RECORD_MS" in device:
        raise ValueError("Device.h still declares a periodic diagnostic timer")


def firmware_sources():
    return [HERE / "Core" / name for name in ("WlanHal.c", "WlanFwdl.c")]


def kernel_objects(work, sources):
    includes = [WDK / f"Include/{VERSION}/km", WDK / f"Include/{VERSION}/shared",
                SDK / f"Include/{VERSION}/shared", SDK / f"Include/{VERSION}/ucrt",
                SDK / f"Include/{VERSION}/um",
                next((TOOLCHAIN / "msvc-crt-headers").rglob("excpt.h")).parent, KMDF_INCLUDE]
    overlay = work / "wdk-overlay.json"
    overlay.write_text(json.dumps({"version": 0, "case-sensitive": False, "roots": [
        {"type": "directory", "name": str(folder), "contents": [
            {"type": "file", "name": str(path.relative_to(folder)), "external-contents": str(path)}
            for path in folder.rglob("*") if path.is_file()]} for folder in includes]}))
    flags = ["clang", "--driver-mode=cl", "--target=arm64-pc-windows-msvc",
             "/nologo", "/c", "/kernel", "/O2", "/GS", "/Zl", "/W4", "/WX", "/Gy",
             "/D_ARM64_", "/DWIN64", "/DWINVER=0x0A00", "/D_WIN32_WINNT=0x0A00",
             "/DNTDDI_VERSION=0x0A000010", "/DKMDF_VERSION_MAJOR=1", "/DKMDF_VERSION_MINOR=33",
             "/clang:-Wno-invalid-token-paste", "/clang:-Wno-nonportable-include-path",
             "/clang:-Wno-ignored-attributes", "/clang:-ivfsoverlay", "/clang:" + str(overlay),
             "/I" + str(HERE), "/I" + str(HERE / "Core"),
             *["/imsvc" + str(folder) for folder in includes]]
    objects = []
    for source in sources:
        obj = work / (source.stem + ".obj")
        run(*flags, "/Tc" + str(source), "/Fo" + str(obj))
        info = subprocess.check_output(["llvm-readobj", "--file-headers", obj], text=True)
        if "IMAGE_FILE_MACHINE_ARM64" not in info:
            raise ValueError(f"{obj.name} is not an ARM64 COFF object")
        objects.append(obj)
    return objects


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--stock-firmware", type=Path, default=STOCK,
                        help="directory with WIFI_RAM_CODE_soc2_2_1{d,e}_1.bin (read only)")
    parser.add_argument("--firmware-only", action="store_true", help="exercise the ROM downloader up to firmware-ready")
    parser.add_argument("--host-only", action="store_true", help="skip the WDK compile")
    args = parser.parse_args()
    driver_policy_test()
    images = [args.stock_firmware / f"WIFI_RAM_CODE_soc2_2_{flavor}_1.bin" for flavor in ("1d", "1e")]
    if not all(image.is_file() for image in images):
        parser.error("stock WLAN RAM images are required for the firmware plan tests")
    with tempfile.TemporaryDirectory(prefix="woa-wlan-core-") as temporary:
        work = Path(temporary)
        host_tests(work, images, args.firmware_only)
        if not args.host_only:
            objects = kernel_objects(work, firmware_sources() if args.firmware_only else CORE)
            print("MtkWlan core: ARM64 kernel objects " + ", ".join(obj.name for obj in objects))


if __name__ == "__main__":
    main()
