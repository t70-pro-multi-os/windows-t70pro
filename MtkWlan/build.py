#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Link the unsigned ARM64 WiFiCx station driver for WLN0 and stage its package."""
import argparse
import configparser
import hashlib
import json
import re
import shutil
import subprocess
import tempfile
from pathlib import Path

PORT = Path(__file__).resolve().parent
ROOT = PORT.parents[1]
WINDOWS = ROOT / "Windows"
TOOLCHAIN = WINDOWS / "Toolchain"
WDK = TOOLCHAIN / "microsoft.windows.wdk.arm64/c"
SDK = TOOLCHAIN / "microsoft.windows.sdk.cpp/c"
VERSION = "10.0.26100.0"
KM_INCLUDE = WDK / f"Include/{VERSION}/km"
KM = WDK / f"Lib/{VERSION}/km/ARM64"
KMDF_INCLUDE = WDK / "Include/wdf/kmdf/1.33"
KMDF_LIB = WDK / "Lib/wdf/kmdf/ARM64/1.33"
# Windows 11 24H2 (26100) ships KMDF 1.33, NetAdapterCx 2.5 and WiFiCx 1.2.
NETCX = "2.5"
WIFICX = "1.2"
DEFAULT_FIRMWARE = Path("/home/builder/src/wt/woa-int/analysis/stock-binaries/vendor_a_firmware")
FIRMWARE = ("WIFI_RAM_CODE_soc2_2_1d_1.bin", "WIFI_RAM_CODE_soc2_2_1e_1.bin")
FRONT = ["Driver.c", "Datapath.c", "Front.c", "Station.c", "WdiTlv.c", "WdiAlloc.cpp", "DataFrame.c", "Diag.c"]
STUB_CORE = PORT / "Tests/Frontend/StubCore.c"
INF = PORT / "MtkWlan.inf"


def run(*command):
    subprocess.run([str(arg) for arg in command], check=True)


def core_sources():
    """The station core, by glob, so the build follows the core's file set."""
    found = sorted(PORT.glob("Wlan*.c")) + sorted((PORT / "Core").glob("*.c"))
    return found


def platform_has_emi_window():
    """True when MTK_WLAN_PLATFORM carries the lease EMI window fields."""
    header = (PORT / "WlanCore.h").read_text()
    match = re.search(r"typedef struct \{(.*?)\} MTK_WLAN_PLATFORM;", header, re.S)
    return bool(match and re.search(r"\bEmiOffset;", match.group(1)) and re.search(r"\bEmiBytes;", match.group(1)))


def check_inf():
    inf = configparser.ConfigParser(allow_no_value=True, interpolation=None, strict=False)
    inf.optionxform = str
    inf.read(INF)
    files = {"MtkWlan.sys", *FIRMWARE}
    install = inf["Install.NT"]
    expected = {
        "Class": inf["Version"]["Class"] == "Net",
        "DriverVer": inf["Version"]["DriverVer"] == "12/16/2026,0.1.0.4",
        "PnpLockdown": inf["Version"]["PnpLockdown"] == "1",
        "Models": inf["Models.NTarm64.10.0...26100"]["%Description%"] == r"Install,ACPI\HANA67B0",
        "SourceDisksFiles": set(inf["SourceDisksFiles"]) == files,
        "CopyFiles": install["CopyFiles"] == "WlanFiles" and set(inf["WlanFiles"]) == files,
        "DestinationDirs": inf["DestinationDirs"]["WlanFiles"] == "13",
        "IfType": install["*IfType"] == "71",
        "MediaType": install["*MediaType"] == "16",
        "PhysicalMediaType": install["*PhysicalMediaType"] == "9",
        "KmdfService": inf["Install.NT.Wdf"]["KmdfService"] == "MtkWlan,Wdf",
        "KmdfLibraryVersion": inf["Wdf"]["KmdfLibraryVersion"] == "1.33",
    }
    bad = [name for name, ok in expected.items() if not ok]
    if bad:
        raise ValueError(f"MtkWlan.inf does not match the package: {bad}")
    driver = (PORT / "Driver.c").read_text()
    if any(f'L"{name}"' not in driver for name in FIRMWARE):
        raise ValueError("Driver.c does not load the firmware files the INF copies")
    return sorted(expected)


def verify_driver(image, link_map):
    info = subprocess.check_output(["llvm-readobj", "--file-headers", "--coff-imports", str(image)], text=True)
    required = ("IMAGE_FILE_MACHINE_ARM64", "IMAGE_SUBSYSTEM_NATIVE",
                "IMAGE_DLL_CHARACTERISTICS_WDM_DRIVER", "WdfVersionBind", "WdfVersionBindClass",
                "IoGetDriverDirectory", "ZwReadFile", "ZwFlushKey", "KeStallExecutionProcessor")
    missing = [field for field in required if field not in info]
    if missing:
        raise ValueError(f"Unexpected ARM64 KMDF driver imports or PE flags: {missing}")
    if "TERMINAL_SERVER_AWARE" in info:
        raise ValueError("Terminal Server aware flag must be clear")
    libraries = sorted(set(re.findall(r"Name: (\S+\.(?:sys|dll|exe))", info, re.I)))
    if not {"wdfldr.sys", "ntoskrnl.exe"} <= {name.lower() for name in libraries}:
        raise ValueError(f"Unexpected import libraries: {libraries}")

    def hex_field(name):
        return int(re.search(r"^\s*" + name + r": (0x[0-9a-fA-F]+)", info, re.M).group(1), 16)

    symbols = {name: int(address, 16) for name, address in re.findall(
        r"^\s*[0-9a-fA-F]{4}:[0-9a-fA-F]{8}\s+(\S+)\s+([0-9a-fA-F]{16})\s+", link_map.read_text(), re.M)}
    if (symbols.get("FxDriverEntry") != hex_field("ImageBase") + hex_field("AddressOfEntryPoint")
            or "DriverEntry" not in symbols or symbols["DriverEntry"] == symbols["FxDriverEntry"]
            or "WlanConnInterrupt" not in symbols or "WlanConnRevoke" not in symbols):
        raise ValueError("Invalid KMDF framework entry or missing CONN lease callbacks")
    imports = {}
    current = None
    for line in info.splitlines():
        name = re.match(r"\s*Name: (\S+)$", line)
        symbol = re.match(r"\s*Symbol: (\S+)", line)
        if name:
            current = name.group(1)
            imports.setdefault(current, [])
        elif symbol and current:
            imports[current].append(symbol.group(1))
    return info, {name: sorted(set(symbols)) for name, symbols in imports.items()}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output-dir", type=Path, help="new directory for the unsigned driver, INF and firmware")
    parser.add_argument("--check-objects", action="store_true",
                        help="compile available station sources without linking or creating a package")
    parser.add_argument("--firmware-dir", type=Path, default=DEFAULT_FIRMWARE,
                        help="directory holding both stock WIFI_RAM_CODE images")
    args = parser.parse_args()
    if not args.check_objects and args.output_dir is None:
        parser.error("--output-dir is required to build a driver package")
    out = args.output_dir.expanduser().resolve() if args.output_dir else None
    if out is not None and out.exists():
        parser.error("output directory must not already exist")
    for name in FIRMWARE:
        if not (args.firmware_dir / name).is_file():
            parser.error(f"stock firmware missing: {args.firmware_dir / name}")
    inf_checks = check_inf()
    emi_window = platform_has_emi_window()
    cores = core_sources()
    stub = not cores
    if stub:
        # Build proof only: the station core is not in the tree yet. The stub
        # answers every core call with MtkWlanNotReady.
        cores = [STUB_CORE]
    includes = [KM_INCLUDE, WDK / f"Include/{VERSION}/shared", SDK / f"Include/{VERSION}/shared",
                SDK / f"Include/{VERSION}/ucrt", SDK / f"Include/{VERSION}/um",
                next((TOOLCHAIN / "msvc-crt-headers").rglob("excpt.h")).parent, KMDF_INCLUDE,
                KM_INCLUDE / f"netcx/kmdf/adapter/{NETCX}", KM_INCLUDE / f"wificx/{WIFICX}", KM_INCLUDE / "wlan/2.0",
                SDK / f"Include/{VERSION}/shared/netcx/shared/1.0"]
    libraries = [KMDF_LIB / "wdfdriverentry.lib", KMDF_LIB / "wdfldr.lib",
                 KM / f"netcx/kmdf/adapter/{NETCX}/netadaptercxstub.lib",
                 KM / f"wificx/{WIFICX}/wificxstub.lib", KM / "wlan/2.0/WificxTLVGenParse.lib",
                 KM / "ntoskrnl.lib", KM / "hal.lib", KM / "libcntpr.lib",
                 KM / "bufferoverflowfastfailk.lib"]
    for path in [*includes, *libraries]:
        if not path.exists():
            parser.error(f"existing WDK component missing: {path}")
    front_sources = [PORT / name for name in FRONT]
    missing = [file.name for file in front_sources if not file.is_file()]
    if missing and not args.check_objects:
        parser.error("station source incomplete: " + ", ".join(missing))
    sources = [file for file in front_sources if file.is_file()] + cores
    inputs = [*sources, INF, Path(__file__).resolve(), PORT / "WlanCore.h", PORT / "ConnWlanInterface.h",
              WINDOWS / "MtkConn/WlanInterface.h",
              *sorted(PORT.glob("*.h")), *libraries]
    hashes = {str(path.relative_to(ROOT)): hashlib.sha256(path.read_bytes()).hexdigest()
              for path in dict.fromkeys(inputs)}
    with tempfile.TemporaryDirectory(prefix="woa-wlan-") as temporary:
        work = Path(temporary)
        package = work / "package"
        package.mkdir()
        overlay = work / "wdk-overlay.json"
        overlay.write_text(json.dumps({"version": 0, "case-sensitive": False, "roots": [
            {"type": "directory", "name": str(folder), "contents": [
                {"type": "file", "name": str(path.relative_to(folder)), "external-contents": str(path)}
                for path in folder.rglob("*") if path.is_file()]} for folder in includes]}))
        flags = ["clang", "--driver-mode=cl", "--target=arm64-pc-windows-msvc",
                 "/nologo", "/c", "/kernel", "/O2", "/GS", "/Zl", "/W4", "/WX", "/Gy",
                 "/D_ARM64_", "/DWIN64", "/DWINVER=0x0A00", "/D_WIN32_WINNT=0x0A00",
                 "/DNTDDI_VERSION=0x0A000010",
                 # Without these WdfMinimumVersionRequired is -1 and the
                 # framework refuses to bind the driver (Code 37).
                 "/DKMDF_VERSION_MAJOR=1", "/DKMDF_VERSION_MINOR=33",
                 "/DNET_VERSION_MAJOR=2", "/DNET_VERSION_MINOR=5",
                 "/DWIFI_VERSION_MAJOR=1", "/DWIFI_VERSION_MINOR=2",
                 f"/DMTK_WLAN_FRONT_PLATFORM_EMI={1 if emi_window else 0}",
                 "/clang:-Wno-invalid-token-paste", "/clang:-Wno-nonportable-include-path",
                 "/clang:-Wno-ignored-attributes", "/clang:-Werror=incompatible-pointer-types",
                 "/clang:-ivfsoverlay", "/clang:" + str(overlay), "/I" + str(PORT),
                 "/I" + str(ROOT / "Silicon/MediaTek/MediaTekPkg/Include"),
                 *["/imsvc" + str(folder) for folder in includes]]
        objects = []
        commands = []
        for source in sources:
            obj = work / (source.stem + ".obj")
            compiler_source = "/Tp" if source.suffix == ".cpp" else "/Tc"
            command = [*flags, compiler_source + str(source), "/Fo" + str(obj)]
            commands.append([str(arg) for arg in command])
            run(*command)
            objects.append(obj)
        if args.check_objects:
            print("WDK ARM64 objects compiled: " + ", ".join(obj.name for obj in objects))
            if missing:
                print("Missing station sources: " + ", ".join(missing))
            return
        image = package / "MtkWlan.sys"
        link_map = work / "MtkWlan.map"
        link = ["lld-link", "/nologo", "/driver:wdm", "/release", "/machine:arm64",
                "/entry:FxDriverEntry", "/nodefaultlib", "/subsystem:native,10.00", "/opt:ref",
                "/dynamicbase", "/nxcompat", "/tsaware:no", "/Brepro",
                "/out:" + str(image), "/map:" + str(link_map), *objects, *libraries]
        commands.append([str(arg) for arg in link])
        run(*link)
        info, imports = verify_driver(image, link_map)
        shutil.copyfile(INF, package / INF.name)
        for name in FIRMWARE:
            shutil.copyfile(args.firmware_dir / name, package / name)
        after = {str(path.relative_to(ROOT)): hashlib.sha256(path.read_bytes()).hexdigest()
                 for path in dict.fromkeys(inputs)}
        if after != hashes:
            raise ValueError("build inputs changed during the build")
        report = {
            "hardware_id": r"ACPI\HANA67B0",
            "status": "ARM64 KMDF WiFiCx station driver linked, unsigned",
            "frameworks": {"KMDF": "1.33", "NetAdapterCx": NETCX, "WiFiCx": WIFICX},
            "station_core": "stub (build proof only, no station core in the tree)" if stub else
                            [str(path.relative_to(ROOT)) for path in cores],
            "platform_emi_window": emi_window,
            "inf_checks": inf_checks,
            "files": {path.name: {"bytes": path.stat().st_size,
                                  "sha256": hashlib.sha256(path.read_bytes()).hexdigest()}
                      for path in sorted(package.iterdir())},
            "firmware_source": str(args.firmware_dir),
            "source_and_library_sha256": hashes,
            "imports": imports,
            "headers": info,
            "commands": commands,
        }
        (package / "verification.json").write_text(json.dumps(report, indent=2) + "\n")
        shutil.copytree(package, out)
    print(f"MtkWlan ARM64 WiFiCx driver linked{' with the stub core' if stub else ''}: {out}")


if __name__ == "__main__":
    main()
