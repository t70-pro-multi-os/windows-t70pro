#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Test WCN0 against stock MT6789 firmware and link its unsigned ARM64 driver."""
import argparse
import configparser
import hashlib
import json
import re
import shutil
from pathlib import Path
import subprocess
import sys
import tempfile

PORT = Path(__file__).resolve().parent
ROOT = PORT.parents[1]
WINDOWS = ROOT / "Windows"
SILICON = ROOT / "Silicon/MediaTek/MediaTekPkg"
CORE = SILICON / "Library/MtkStpCoreLib"
TOOLCHAIN = WINDOWS / "Toolchain"
WDK = TOOLCHAIN / "microsoft.windows.wdk.arm64/c"
SDK = TOOLCHAIN / "microsoft.windows.sdk.cpp/c"
VERSION = "10.0.26100.0"
KM = WDK / f"Lib/{VERSION}/km/ARM64"
KMDF_INCLUDE = WDK / "Include/wdf/kmdf/1.33"
KMDF_LIB = WDK / "Lib/wdf/kmdf/ARM64/1.33"
DRIVER = PORT / "Driver.c"
INF = PORT / "MtkConn.inf"
BOOTSTRAP = PORT / "Bootstrap.c"
FIRMWARE = PORT / "Firmware.c"
WLAN_COMMAND = PORT / "WlanCommand.c"
WLAN_FIRMWARE = PORT / "WlanFirmware.c"
RADIO_CHANNELS = PORT / "RadioChannels.c"
RADIO_PDO = PORT / "RadioPdo.c"
SCO_PACKET = PORT / "ScoPacket.c"
SCO_STREAM = PORT / "ScoStream.c"
SCO_CVSD = PORT / "ScoCvsd.c"
PMIC = [WINDOWS / "MtkSpm" / name for name in ("PmicClient.c", "PmicLeaseClient.c")]
CONN_CORE = [CORE / f"MtkConn{name}.c" for name in ("Boot", "Power", "Rails", "Rom")]
CONN_CORE.append(CORE / "MtkVcn28Core.c")


def run(*command):
    subprocess.run([str(arg) for arg in command], check=True)


def firmware_names():
    names = set(re.findall(r'L"(soc2_2_ram_[^"]+\.bin)"', FIRMWARE.read_text()))
    names.update(re.findall(r'L"(WIFI_RAM_CODE_[^"]+\.bin)"', FIRMWARE.read_text()))
    inf = configparser.ConfigParser(allow_no_value=True, interpolation=None)
    inf.optionxform = str
    inf.read(INF)
    files = names | {"MtkConn.sys"}
    if (len(names) != 8 or set(inf["SourceDisksFiles"]) != files or set(inf["ConnFiles"]) != files
            or inf["Install.NT"]["CopyFiles"] != "ConnFiles"
            or inf["DestinationDirs"]["ConnFiles"] != "13"
            or inf["Models.NTarm64.10.0...26100"]["%Description%"] != r"Install,ACPI\HANA6796"
            or inf["Install.NT.Wdf"]["KmdfService"] != "MtkConn,Wdf"
            or inf["Wdf"]["KmdfLibraryVersion"] != "1.33"):
        raise ValueError("CONN firmware names or Windows driver INF do not match the package")
    return sorted(names)


def attempt_version():
    match = re.search(r"(?m)^DriverVer=[^,]+,([0-9]+(?:\.[0-9]+){3})\s*$", INF.read_text())
    if not match:
        raise ValueError("CONN INF DriverVer is not a four-component version")
    components = [int(part) for part in match.group(1).split(".")]
    if any(part > 255 for part in components):
        raise ValueError("CONN INF DriverVer cannot fit the start-attempt cookie")
    return "0x" + "".join(f"{part:02x}" for part in components) + "U"


def verify_driver(image, link_map):
    info = subprocess.check_output(["llvm-readobj", "--file-headers", "--coff-imports", image], text=True)
    required = ("IMAGE_FILE_MACHINE_ARM64", "IMAGE_SUBSYSTEM_NATIVE", "IMAGE_DLL_CHARACTERISTICS_WDM_DRIVER",
                "WdfVersionBind", "BCryptHash", "IoGetDeviceObjectPointer", "IoGetDriverDirectory", "ZwReadFile",
                "IoOpenDeviceRegistryKey", "ZwFlushKey", "ZwDeleteValueKey")
    if not all(field in info for field in required):
        raise ValueError("Unexpected ARM64 KMDF driver imports or PE flags")
    if "TERMINAL_SERVER_AWARE" in info:
        raise ValueError("Terminal Server aware flag must be clear")

    def hex_field(name):
        return int(re.search(r"^\s*" + name + r": (0x[0-9a-fA-F]+)", info, re.M).group(1), 16)

    symbols = {name: int(address, 16) for name, address in re.findall(
        r"^\s*[0-9a-fA-F]{4}:[0-9a-fA-F]{8}\s+(\S+)\s+([0-9a-fA-F]{16})\s+",
        link_map.read_text(), re.M)}
    if (symbols["FxDriverEntry"] != hex_field("ImageBase") + hex_field("AddressOfEntryPoint")
            or symbols["DriverEntry"] == symbols["FxDriverEntry"]
            or "ConnScoInterrupt" not in symbols or "ConnWlanInterrupt" not in symbols
            or "MtkScoStreamInterrupt" not in symbols or "MtkScoDecodePacket" not in symbols
            or "MtkHfpCvsdEncode" not in symbols or "MtkHfpCvsdDecode" not in symbols
            or "MtkConnStageWlanEmi" not in symbols or "MtkWlanRamPlan" not in symbols
            or "ConnD0EntryPostInterruptsEnabled" not in symbols):
        raise ValueError("Invalid KMDF framework entry")
    bind = json.loads(subprocess.check_output(
        [sys.executable, WINDOWS / "kmdf_bind.py", image, "--map", link_map], text=True))
    return info, bind


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--stock-firmware", type=Path,
                        default=ROOT.parent / "analysis/stock-binaries/vendor_a_firmware")
    parser.add_argument("--wlan-firmware-dir", type=Path, help="directory with both stock WLAN RAM images (defaults to --stock-firmware)")
    parser.add_argument("--output-dir", type=Path, help="new directory for the unsigned driver and stock ROM files")
    parser.add_argument("--link-map", type=Path, help="save the production linker map for machine-code tests")
    args = parser.parse_args()
    version_flag = "MTK_CONN_ATTEMPT_VERSION=" + attempt_version()
    if args.output_dir and args.output_dir.exists():
        parser.error("output directory must not exist")
    includes = [WDK / f"Include/{VERSION}/km", WDK / f"Include/{VERSION}/shared",
                SDK / f"Include/{VERSION}/shared", SDK / f"Include/{VERSION}/ucrt",
                SDK / f"Include/{VERSION}/um",
                next((TOOLCHAIN / "msvc-crt-headers").rglob("excpt.h")).parent, KMDF_INCLUDE]
    with tempfile.TemporaryDirectory(prefix="woa-conn-") as temporary:
        work = Path(temporary)
        package = work / "package"
        package.mkdir()
        for name in firmware_names():
            directory = (args.wlan_firmware_dir or args.stock_firmware) if name.startswith("WIFI_RAM_CODE_") else args.stock_firmware
            shutil.copyfile(directory / name, package / name)
        shutil.copyfile(INF, package / INF.name)
        test_flags = ["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-g", "-O1",
                      "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-Wno-multichar",
                      "-D" + version_flag,
                      "-I", PORT / "Tests/include", "-I", WINDOWS / "MtkBtif/Tests/include",
                      "-I", SILICON / "Include"]
        bootstrap_test = work / "bootstrap-test"
        run(*test_flags, BOOTSTRAP, FIRMWARE, WLAN_FIRMWARE, PORT / "Tests/BootstrapTest.c",
            *CONN_CORE, "-lcrypto", "-o", bootstrap_test)
        run(bootstrap_test, package)
        driver_test = work / "driver-test"
        run(*test_flags, PORT / "Tests/DriverTest.c", RADIO_CHANNELS, SCO_PACKET, SCO_STREAM, SCO_CVSD,
            "-o", driver_test)
        run(driver_test)
        sco_packet_test = work / "sco-packet-test"
        run(*test_flags, SCO_PACKET, PORT / "Tests/ScoPacketTest.c", "-o", sco_packet_test)
        run(sco_packet_test)
        sco_stream_test = work / "sco-stream-test"
        run(*test_flags, SCO_PACKET, SCO_STREAM, PORT / "Tests/ScoStreamTest.c", "-o", sco_stream_test)
        run(sco_stream_test)
        sco_cvsd_test = work / "sco-cvsd-test"
        run(*test_flags, SCO_CVSD, PORT / "Tests/ScoCvsdTest.c", "-lm", "-o", sco_cvsd_test)
        run(sco_cvsd_test)
        radio_test = work / "radio-channels-test"
        run(*test_flags, RADIO_CHANNELS, CORE / "MtkStpFull.c",
            PORT / "Tests/RadioChannelsTest.c", "-o", radio_test)
        run(radio_test)
        radio_pdo_test = work / "radio-pdo-test"
        run(*test_flags, "-ffunction-sections", "-Wl,--gc-sections",
            RADIO_CHANNELS, PORT / "Tests/RadioPdoTest.c", "-o", radio_pdo_test)
        run(radio_pdo_test)
        wlan_command_test = work / "wlan-command-test"
        run(*test_flags, WLAN_COMMAND, PORT / "Tests/WlanCommandTest.c",
            "-o", wlan_command_test)
        run(wlan_command_test)
        wlan_firmware_test = work / "wlan-firmware-test"
        run(*test_flags, WLAN_FIRMWARE, PORT / "Tests/WlanFirmwareTest.c",
            "-o", wlan_firmware_test)
        wlan_images = [
            package / f"WIFI_RAM_CODE_soc2_2_{flavor}_1.bin"
            for flavor in ("1d", "1e")
        ]
        run(wlan_firmware_test, *wlan_images)
        run(sys.executable, WINDOWS / "test-kmdf-bind.py")

        overlay = work / "wdk-overlay.json"
        overlay.write_text(json.dumps({"version": 0, "case-sensitive": False, "roots": [
            {"type": "directory", "name": str(folder), "contents": [
                {"type": "file", "name": str(path.relative_to(folder)), "external-contents": str(path)}
                for path in folder.rglob("*") if path.is_file()]} for folder in includes]}))
        flags = ["clang", "--driver-mode=cl", "--target=arm64-pc-windows-msvc",
                 "/nologo", "/c", "/kernel", "/O2", "/GS", "/Zl", "/W4", "/WX", "/Gy",
                 "/D_ARM64_", "/DWIN64", "/D" + version_flag,
                 "/DWINVER=0x0A00", "/D_WIN32_WINNT=0x0A00",
                 "/DNTDDI_VERSION=0x0A000010",
                 # wdffuncenum.h sets WdfMinimumVersionRequired from KMDF_VERSION_MINOR;
                 # without it the value is (ULONG)-1 and the framework refuses to bind.
                 "/DKMDF_VERSION_MAJOR=1", "/DKMDF_VERSION_MINOR=33", "/clang:-Wno-invalid-token-paste",
                 "/clang:-Wno-nonportable-include-path", "/clang:-Wno-ignored-attributes",
                 "/clang:-ivfsoverlay", "/clang:" + str(overlay), "/I" + str(SILICON / "Include"),
                 *["/imsvc" + str(folder) for folder in includes]]
        run(*flags, "/Tc" + str(WLAN_COMMAND), "/Fo" + str(work / "WlanCommand.obj"))
        sources = (DRIVER, PORT / "ConnAcpiReady.c", BOOTSTRAP, FIRMWARE, WLAN_FIRMWARE, RADIO_CHANNELS,
                   RADIO_PDO, SCO_PACKET, SCO_STREAM, SCO_CVSD, *PMIC, *CONN_CORE)
        objects = []
        for source in sources:
            obj = work / (source.stem + ".obj")
            run(*flags, "/Tc" + str(source), "/Fo" + str(obj))
            objects.append(obj)
        image = package / "MtkConn.sys"
        link_map = work / "MtkConn.map"
        run("lld-link", "/nologo", "/driver:wdm", "/release", "/machine:arm64", "/entry:FxDriverEntry",
            "/nodefaultlib", "/subsystem:native,10.00", "/opt:ref", "/dynamicbase", "/nxcompat", "/tsaware:no", "/Brepro",
            "/out:" + str(image), "/map:" + str(link_map), *objects,
            KMDF_LIB / "wdfdriverentry.lib", KMDF_LIB / "wdfldr.lib",
            KM / "ntoskrnl.lib", KM / "hal.lib", KM / "cng.lib", KM / "libcntpr.lib",
            KM / "bufferoverflowfastfailk.lib")
        imports, bind = verify_driver(image, link_map)
        if args.link_map:
            with args.link_map.open("xb") as destination:
                destination.write(link_map.read_bytes())
        if args.output_dir:
            report = {
                "hardware_id": r"ACPI\HANA6796",
                "status": "ARM64 KMDF linked, unsigned",
                "files_sha256": {path.name: hashlib.sha256(path.read_bytes()).hexdigest()
                                 for path in sorted(package.iterdir())},
                "sco_packet_core": {
                    "arm64_coff_bytes": (work / "ScoPacket.obj").stat().st_size,
                    "sha256": hashlib.sha256(SCO_PACKET.read_bytes()).hexdigest(),
                    "runtime_linked": True,
                    "scope": "SCO packet geometry and validity checks used for encoded SRAM transfer",
                },
                "sco_irq": {
                    "gsiv": 439,
                    "wdf_isr_linked": True,
                    "handler": "ConnScoInterrupt",
                    "acknowledges_status_only": False,
                    "packet_transfer_linked": True,
                    "hfp_audio_endpoint": False,
                },
                "sco_pcm": {
                    "runtime_linked": True,
                    "codec": "CVSD",
                    "rate_hz": 8000,
                    "channels": 1,
                    "bits_per_sample": 16,
                    "tx_block_frames": 60,
                    "rx_block_frames": 30,
                },
                "sco_source_sha256": {
                    str(path.relative_to(ROOT)): hashlib.sha256(path.read_bytes()).hexdigest()
                    for path in (DRIVER, BOOTSTRAP, SCO_PACKET, SCO_STREAM, SCO_CVSD,
                                 PORT / "ScoInterface.h", PORT / "ScoPacket.h", PORT / "ScoStream.h",
                                 PORT / "BtifInterface.h", PORT / "BtifDeviceInterface.h",
                                 PORT / "ScoCvsd.h", PORT / "Tests/DriverTest.c",
                                 PORT / "Tests/ScoPacketTest.c", PORT / "Tests/ScoStreamTest.c", PORT / "Tests/ScoCvsdTest.c",
                                 PORT / "Tests/include/wdf.h", PORT / "Tests/include/wdm.h",
                                 Path(__file__).resolve())
                },
                "wlan_irq": {
                    "gsiv": 441,
                    "wdf_isr_linked": True,
                    "handler": "ConnWlanInterrupt",
                    "reported_inactive_while_wlan_off": True,
                    "stock_ack": "WPDMA_INT_STA write-1-to-clear, only while a WLAN function holds driver own",
                    "wlan_function_on_linked": False,
                    "runtime_emi_staging": "A-die selected SHA-256 verified stock image; two EMI regions copied and read back",
                },
                "kmdf_bind": bind,
                "imports": imports,
            }
            (package / "verification.json").write_text(json.dumps(report, indent=2) + "\n")
            shutil.copytree(package, args.output_dir)
        print("MtkConn ARM64 KMDF driver linked with the WDK and stock ROMs")


if __name__ == "__main__":
    main()
