#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the unsigned MT6789 MBBCx driver with an existing Windows ARM64 WDK."""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import tempfile

PORT = Path(__file__).resolve().parent
WINDOWS = PORT.parent
ROOT = WINDOWS.parent
TOOLCHAIN = WINDOWS / "Toolchain"
WDK = TOOLCHAIN / "microsoft.windows.wdk.arm64/c"
SDK = TOOLCHAIN / "microsoft.windows.sdk.cpp/c"
VERSION = "10.0.26100.0"
KM_INCLUDE = WDK / f"Include/{VERSION}/km"
KM = WDK / f"Lib/{VERSION}/km/ARM64"
KMDF_INCLUDE = WDK / "Include/wdf/kmdf/1.33"
KMDF_LIB = WDK / "Lib/wdf/kmdf/ARM64/1.33"
NETCX = "2.5"
MBBCX = "1.0"
PLATFORM = ROOT / "Silicon/MediaTek/MediaTekPkg/Include"
SOURCES = (
    "MdmDevice", "MdmControl", "MdmData", "MdmFs", "FsTransport", "CcciCcifCore", "CcifHif", "CcciRing",
    "LkCcciTags", "MdSmem", "MdRuntime", "MdPower", "MdBoot", "MdRpc", "MbimCore", "AtEngine",
    "DpmaifDescriptor", "DpmaifRing", "DpmaifHwCore", "DpmaifTxPacket", "DpmaifSgCore",
    "DpmaifWdmDma",
)


def run(*command):
    subprocess.run([str(arg) for arg in command], check=True)


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output-dir", type=Path, required=True, help="new output directory")
    out = parser.parse_args().output_dir.expanduser().resolve()
    if out.exists():
        parser.error("output directory must not already exist")
    includes = [KM_INCLUDE, WDK / f"Include/{VERSION}/shared", SDK / f"Include/{VERSION}/shared",
                SDK / f"Include/{VERSION}/ucrt", SDK / f"Include/{VERSION}/um",
                next((TOOLCHAIN / "msvc-crt-headers").rglob("excpt.h")).parent, KMDF_INCLUDE,
                KM_INCLUDE / f"netcx/kmdf/adapter/{NETCX}", KM_INCLUDE / f"mbbcx/{MBBCX}",
                SDK / f"Include/{VERSION}/shared/netcx/shared/1.0"]
    libs = [KMDF_LIB / "wdfdriverentry.lib", KMDF_LIB / "wdfldr.lib",
            KM / f"netcx/kmdf/adapter/{NETCX}/netadaptercxstub.lib", KM / f"mbbcx/{MBBCX}/mbbcxstub.lib",
            KM / "ntoskrnl.lib", KM / "hal.lib", KM / "libcntpr.lib",
            KM / "bufferoverflowfastfailk.lib", KM / "cng.lib"]
    inf = PORT / "MtkMdm.inf"
    if r"Install,ACPI\HANA67B8" not in inf.read_text() or r"%13%\MtkMdm.sys" not in inf.read_text():
        parser.error("unexpected driver binding in MtkMdm.inf")
    sources = [PORT / f"{name}.c" for name in SOURCES]
    inputs = [*sources, *sorted(PORT.glob("*.h")), WINDOWS / "MtkSpm/MdPowerInterface.h",
              *[PLATFORM / "Library" / f"Mtk{name}.h" for name in
                ("MdPrm", "CcciMemoryHandoff", "CcciRuntimeHandoff")], inf, Path(__file__).resolve(), *libs]
    hashes = {str(path.relative_to(ROOT)): sha(path) for path in inputs}
    with tempfile.TemporaryDirectory(prefix="mtk-mdm-") as temporary:
        work = Path(temporary)
        overlay = work / "wdk.json"
        overlay.write_text(json.dumps({"version": 0, "case-sensitive": False, "roots": [
            {"type": "directory", "name": str(folder), "contents": [
                {"type": "file", "name": str(path.relative_to(folder)), "external-contents": str(path)}
                for path in folder.rglob("*") if path.is_file()]} for folder in includes]}))
        flags = ["clang", "--driver-mode=cl", "--target=arm64-pc-windows-msvc",
                 "/nologo", "/c", "/kernel", "/O2", "/GS", "/Zl", "/W4", "/WX", "/Gy",
                 "/D_ARM64_", "/DWIN64", "/DWINVER=0x0A00", "/D_WIN32_WINNT=0x0A00",
                 "/DNTDDI_VERSION=0x0A000010", "/DKMDF_VERSION_MAJOR=1", "/DKMDF_VERSION_MINOR=33",
                 "/DNET_VERSION_MAJOR=2", "/DNET_VERSION_MINOR=5", "/DMBB_VERSION_MAJOR=1",
                 "/DMBB_VERSION_MINOR=0", "/clang:-Wno-invalid-token-paste",
                 "/clang:-Wno-nonportable-include-path", "/clang:-Wno-ignored-attributes",
                 "/clang:-ivfsoverlay", "/clang:" + str(overlay), "/I" + str(PLATFORM),
                 *["/imsvc" + str(folder) for folder in includes]]
        objects = []
        for source in sources:
            obj = work / f"{source.stem}.obj"
            run(*flags, "/Tc" + str(source), "/Fo" + str(obj))
            objects.append(obj)

        package = work / "package"
        package.mkdir()
        image = package / "MtkMdm.sys"
        linkmap = work / "MtkMdm.map"
        run("lld-link", "/nologo", "/driver:wdm", "/release", "/machine:arm64",
            "/entry:FxDriverEntry", "/nodefaultlib", "/subsystem:native,10.00", "/opt:ref",
            "/dynamicbase", "/nxcompat", "/tsaware:no", "/Brepro", "/out:" + str(image),
            "/map:" + str(linkmap), *objects, *libs)
        info = subprocess.check_output(["llvm-readobj", "--file-headers", "--coff-imports", image], text=True)
        required = ("IMAGE_FILE_MACHINE_ARM64", "IMAGE_SUBSYSTEM_NATIVE", "WdfVersionBind",
                    "WdfVersionBindClass", "ExGetPrmInterface", "IoGetDeviceInterfaces", "IoGetDeviceDirectory", "IoGetDmaAdapter")
        missing = [symbol for symbol in required if symbol not in info]
        if missing:
            raise ValueError("Missing PE fields or imports " + ", ".join(missing))
        symbols = linkmap.read_text()
        for name in ("MbbDriverGlobals", "NetDriverGlobals", "MbimCoreAtReceive",
                     "MtkCcifHifWriteHandshake2", "MtkDpmaifV1ServiceInterrupt"):
            if name not in symbols:
                raise ValueError(f"Missing runtime path in PE link map: {name}")
        if hashes != {str(path.relative_to(ROOT)): sha(path) for path in inputs}:
            raise ValueError("Build inputs changed during compilation")
        shutil.copyfile(inf, package / inf.name)
        version = {"hardware_id": r"ACPI\HANA67B8", "signed": False,
                   "frameworks": {"KMDF": "1.33", "MBBCx": MBBCX, "NetAdapterCx": NETCX},
                   "inputs": hashes, "output": {path.name: sha(path) for path in package.iterdir()}}
        (package / "verification.json").write_text(json.dumps(version, indent=2) + "\n")
        shutil.copytree(package, out)
    print(f"MtkMdm ARM64 MBBCx driver linked: {out}")


if __name__ == "__main__":
    main()
