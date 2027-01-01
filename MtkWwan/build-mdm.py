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
    "MdmDevice", "MdmControl", "MdmVoice", "SimMux", "MdmData", "MdmFs", "MdmDisk", "MdmBattery", "MdmPlatform", "FsTransport",
    "FsServer", "CcciCcifCore", "CcifHif", "CcciRing", "LkCcciTags", "MdCcb", "MdSmem", "MdRuntime", "MdPower",
    "MdBoot", "MdRpc", "MdException", "MdImage", "Ext4Read", "MbimCore", "AtEngine",
    "DpmaifDescriptor", "DpmaifRing", "DpmaifHwCore", "DpmaifTxPacket", "DpmaifSgCore",
    "DpmaifWdmDma",
)


def run(*command):
    subprocess.run([str(arg) for arg in command], check=True)


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def test_arm64(path, source_name, label):
    import pefile
    from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM
    from unicorn.arm64_const import UC_ARM64_REG_LR, UC_ARM64_REG_PC, UC_ARM64_REG_SP, UC_ARM64_REG_X0

    pe = pefile.PE(str(path), fast_load=True)
    assert pe.FILE_HEADER.Machine == 0xaa64
    assert not pe.OPTIONAL_HEADER.DATA_DIRECTORY[1].VirtualAddress
    base = pe.OPTIONAL_HEADER.ImageBase
    runner = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    runner.mem_map(base, (pe.OPTIONAL_HEADER.SizeOfImage + 4095) & ~4095)
    runner.mem_write(base, pe.get_memory_mapped_image())
    stack, stop = 0x70000000, 0x60000000
    runner.mem_map(stack, 65536)
    runner.mem_map(stop, 4096)
    runner.reg_write(UC_ARM64_REG_SP, stack + 65536 - 16)
    runner.reg_write(UC_ARM64_REG_LR, stop)
    runner.emu_start(base + pe.OPTIONAL_HEADER.AddressOfEntryPoint, stop,
                     timeout=10000000, count=50000000)
    assert runner.reg_read(UC_ARM64_REG_PC) == stop
    line = runner.reg_read(UC_ARM64_REG_X0)
    assert line == 0, f"{source_name}:{line}"
    print(f"ARM64 {label} tests passed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output-dir", type=Path, required=True, help="new output directory")
    parser.add_argument("--test-cooling", action="store_true",
                        help="execute modem cooling callbacks in ARM64 emulation before packaging")
    args = parser.parse_args()
    out = args.output_dir.expanduser().resolve()
    if out.exists():
        parser.error("output directory must not already exist")
    includes = [KM_INCLUDE, WDK / f"Include/{VERSION}/shared", SDK / f"Include/{VERSION}/shared",
                SDK / f"Include/{VERSION}/ucrt", SDK / f"Include/{VERSION}/um",
                next((TOOLCHAIN / "msvc-crt-headers").rglob("excpt.h")).parent, KMDF_INCLUDE,
                KM_INCLUDE / f"netcx/kmdf/adapter/{NETCX}", KM_INCLUDE / f"mbbcx/{MBBCX}",
                SDK / f"Include/{VERSION}/shared/netcx/shared/1.0"]
    libs = [KMDF_LIB / "wdfdriverentry.lib", KMDF_LIB / "wdfldr.lib",
            KM / "ntoskrnl.lib", KM / "hal.lib", KM / "libcntpr.lib", KM / "volatileaccessk.lib",
            KM / "bufferoverflowfastfailk.lib", KM / "cng.lib"]
    net_libs = [KMDF_LIB / "wdfdriverentry.lib", KMDF_LIB / "wdfldr.lib",
                KM / f"netcx/kmdf/adapter/{NETCX}/netadaptercxstub.lib", KM / f"mbbcx/{MBBCX}/mbbcxstub.lib",
                KM / "ntoskrnl.lib", KM / "hal.lib", KM / "libcntpr.lib", KM / "volatileaccessk.lib",
                KM / "bufferoverflowfastfailk.lib"]
    inf = PORT / "MtkMdm.inf"
    net_inf = PORT / "MtkMdmNet.inf"
    if r"Install,ACPI\HANA67B8" not in inf.read_text() or r"%13%\MtkMdm.sys" not in inf.read_text():
        parser.error("unexpected driver binding in MtkMdm.inf")
    if (r"Install,MTKMDM\EXEC0" not in net_inf.read_text() or
            r"Install,MTKMDM\EXEC1" not in net_inf.read_text() or
            r"%13%\MtkMdmNet.sys" not in net_inf.read_text()):
        parser.error("unexpected driver binding in MtkMdmNet.inf")
    sources = [PORT / f"{name}.c" for name in SOURCES]
    net_source = PORT / "MdmNet.c"
    inputs = [*sources, net_source, *sorted(PORT.glob("*.h")), WINDOWS / "MtkSpm/MdPowerInterface.h",
              WINDOWS / "MtkSpm/PmicInterface.h", WINDOWS / "Tools/T70DriverTrace.h", WINDOWS / "Tools/T70Delay.h", WINDOWS / "Tools/T70NetTx.h",
              *[PORT / f"Tests/{name}.c" for name in ("MdmDataIoTest", "MdSmemFailureTest", "MdmDiskTest", "MdmControlTest",
                                                       "MdmDeviceTest", "MdmNetTest", "MbimCapsTest")],
              *[PLATFORM / "Library" / f"Mtk{name}.h" for name in
                ("MdPrm", "CcciMemoryHandoff", "CcciRuntimeHandoff")], inf, net_inf, Path(__file__).resolve(),
              *sorted(set([*libs, *net_libs]))]
    if args.test_cooling:
        inputs.append(PORT / "Tests/MdmCoolingTest.c")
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
        net_obj = work / "MdmNet.obj"
        run(*flags, "/Tc" + str(net_source), "/Fo" + str(net_obj))

        tests = {}

        def emulate(label, *names):
            """Link the test, which is the first name, with production sources and run it."""
            test_objects = []
            for name in names:
                obj = work / f"{Path(names[0]).stem}-{Path(name).stem}.obj"
                run(*flags, "/GS-", "/Gw", "/Tc" + str(PORT / f"{name}.c"), "/Fo" + str(obj))
                test_objects.append(obj)
            test = work / f"{Path(names[0]).stem}.exe"
            run("lld-link", "/nologo", "/machine:arm64", "/subsystem:native", "/nodefaultlib",
                "/entry:TestMain", "/opt:ref", "/out:" + str(test), *test_objects, KM / "libcntpr.lib")
            test_arm64(test, f"{names[0]}.c", label)
            tests[label] = sha(test)

        if args.test_cooling:
            emulate("modem cooling callback and CCIF queue", "Tests/MdmCoolingTest", "CcifHif", "CcciRing",
                    "CcciCcifCore")
        emulate("DPMAIF I/O and power lease", "Tests/MdmDataIoTest", "DpmaifHwCore")
        emulate("shared-memory layout diagnostics", "Tests/MdSmemFailureTest", "MdSmem", "MdCcb", "LkCcciTags")
        emulate("aligned firmware reads and cancellation", "Tests/MdmDiskTest", "MdImage")
        emulate("modem start, services, exception and stop", "Tests/MdmControlTest", "MdmVoice", "MdBoot", "MdPower",
                "MdException", "MdRpc", "MdRuntime", "MdSmem", "MdCcb", "LkCcciTags", "CcifHif", "CcciRing",
                "CcciCcifCore", "FsTransport", "FsServer")
        emulate("driver object, modem thread and stop order", "Tests/MdmDeviceTest", "MdException", "MdmVoice")
        emulate("MBBCx/NetAdapterCx client executor and packet rings", "Tests/MdmNetTest")
        emulate("MBIM device-capability response and padding", "Tests/MbimCapsTest", "MbimCore", "AtEngine")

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
                    "ExGetPrmInterface", "IoGetDeviceInterfaces", "IoGetDeviceDirectory",
                    "IoGetDmaAdapter", "IoOpenDeviceRegistryKey", "ZwSetValueKey")
        missing = [symbol for symbol in required if symbol not in info]
        if missing:
            raise ValueError("Missing PE fields or imports in MtkMdm.sys: " + ", ".join(missing))
        symbols = linkmap.read_text()
        for name in ("MbimCoreAtReceive", "MbimCorePhoneStatus", "MbimCorePhoneRequest",
                     "MdmVoiceService", "MdmVoiceReceive", "SimMuxStart", "SimMuxFeed", "SimMuxWrite",
                     "MbimLinesSelect", "MbimLineSms", "MtkCcifHifWriteHandshake2", "MtkCcifThermalUpdate",
                     "MtkDpmaifV1ServiceInterrupt", "MtkMdExceptionRun", "MdmFsServe", "MdmRpcReply",
                     "MdmDiskLoadDrdi", "MdmDiskImportNvram"):
            if name not in symbols:
                raise ValueError(f"Missing runtime path in MtkMdm PE link map: {name}")

        net_package = package / "MtkMdmNet"
        net_package.mkdir()
        net_image = net_package / "MtkMdmNet.sys"
        net_linkmap = work / "MtkMdmNet.map"
        run("lld-link", "/nologo", "/driver:wdm", "/release", "/machine:arm64",
            "/entry:FxDriverEntry", "/nodefaultlib", "/subsystem:native,10.00", "/opt:ref",
            "/dynamicbase", "/nxcompat", "/tsaware:no", "/Brepro", "/out:" + str(net_image),
            "/map:" + str(net_linkmap), net_obj, *net_libs)
        net_info = subprocess.check_output(["llvm-readobj", "--file-headers", "--coff-imports", net_image], text=True)
        net_required = ("IMAGE_FILE_MACHINE_ARM64", "IMAGE_SUBSYSTEM_NATIVE", "WdfVersionBind",
                        "WdfVersionBindClass")
        net_missing = [symbol for symbol in net_required if symbol not in net_info]
        if net_missing:
            raise ValueError("Missing PE fields or imports in MtkMdmNet.sys: " + ", ".join(net_missing))
        net_symbols = net_linkmap.read_text()
        for name in ("MbbDriverGlobals", "NetDriverGlobals"):
            if name not in net_symbols:
                raise ValueError(f"Missing runtime path in MtkMdmNet PE link map: {name}")

        if hashes != {str(path.relative_to(ROOT)): sha(path) for path in inputs}:
            raise ValueError("Build inputs changed during compilation")
        shutil.copyfile(inf, package / inf.name)
        shutil.copyfile(net_inf, net_package / net_inf.name)
        net_version = {"hardware_ids": [r"MTKMDM\EXEC0", r"MTKMDM\EXEC1"], "signed": False,
                       "frameworks": {"KMDF": "1.33", "MBBCx": MBBCX, "NetAdapterCx": NETCX},
                       "output": {path.name: sha(path) for path in net_package.iterdir()}}
        (net_package / "verification.json").write_text(json.dumps(net_version, indent=2) + "\n")
        version = {"hardware_id": r"ACPI\HANA67B8", "signed": False,
                   "frameworks": {"KMDF": "1.33", "MBBCx": MBBCX, "NetAdapterCx": NETCX},
                   "emulated_tests_passed": tests, "inputs": hashes,
                   "output": {path.name: sha(path) for path in package.iterdir() if path.is_file()}}
        (package / "verification.json").write_text(json.dumps(version, indent=2) + "\n")
        shutil.copytree(package, out)
    print(f"MtkMdm + MtkMdmNet ARM64 drivers linked: {out}")


if __name__ == "__main__":
    main()
