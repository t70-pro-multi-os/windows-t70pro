#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Opt-in compile of BTIF code using the existing WDK."""
from pathlib import Path
import argparse
import json
import subprocess
import sys
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
target = parser.add_mutually_exclusive_group()
target.add_argument("--object", type=Path, help="retain the compiled BTIF owner object")
target.add_argument("--hci-object", type=Path, help="compile the HCI packet adapter")
target.add_argument("--vendor-object", type=Path, help="compile controller initialization")
target.add_argument("--nvdata-object", type=Path, help="compile the stock NVRAM reader")
target.add_argument("--ext4-object", type=Path, help="compile the read-only ext4 core")
target.add_argument("--dma-object", type=Path, help="compile the BTIF APDMA channel code")
target.add_argument("--hci-test-object", type=Path, help="compile the HCI test fixture")
args = parser.parse_args()
here = Path(__file__).resolve().parent
toolchain = here.parent / "Toolchain"
wdk = toolchain / "microsoft.windows.wdk.arm64/c"
sdk = toolchain / "microsoft.windows.sdk.cpp/c"
crt = next((toolchain / "msvc-crt-headers").rglob("excpt.h")).parent
includes = [wdk / "Include/10.0.26100.0/km", wdk / "Include/10.0.26100.0/shared",
    sdk / "Include/10.0.26100.0/shared", sdk / "Include/10.0.26100.0/ucrt",
    sdk / "Include/10.0.26100.0/um", crt, wdk / "Include/wdf/kmdf/1.33"]
for folder in includes:
    if not folder.is_dir():
        raise SystemExit(f"Existing WDK directory unavailable: {folder}")
with tempfile.TemporaryDirectory(prefix="woa-btif-wdk-") as tmp:
    overlay = Path(tmp) / "wdk-overlay.json"
    overlay.write_text(json.dumps({"version": 0, "case-sensitive": False, "roots": [
        {"type": "directory", "name": str(folder), "contents": [
            {"type": "file", "name": str(p.relative_to(folder)), "external-contents": str(p)}
            for p in folder.rglob("*") if p.is_file()]} for folder in includes]}))
    command = ["clang", "--driver-mode=cl"] if sys.platform == "darwin" else ["clang-cl"]
    command += ["--target=arm64-pc-windows-msvc", "/nologo", "/c", "/kernel", "/O2", "/GS", "/Zl", "/W3",
        "/D_ARM64_", "/DWIN64", "/DWINVER=0x0A00", "/D_WIN32_WINNT=0x0A00",
        # wdffuncenum.h sets WdfMinimumVersionRequired from KMDF_VERSION_MINOR;
        # without it the value is (ULONG)-1 and the framework refuses to bind.
        "/DKMDF_VERSION_MAJOR=1", "/DKMDF_VERSION_MINOR=33",
        "/clang:-Wno-invalid-token-paste", "/clang:-Wno-nonportable-include-path",
        "/clang:-Wno-ignored-attributes", "/clang:-Werror=incompatible-pointer-types",
        "/clang:-ivfsoverlay", "/clang:" + str(overlay)]
    command += ["/imsvc" + str(p) for p in includes]
    source, obj = here / "Driver.c", args.object or Path(tmp) / "BtifOwner.obj"
    command += ["/I" + str(here.parents[1] / "Silicon/MediaTek/MediaTekPkg/Include")]
    if args.hci_object or args.hci_test_object or args.dma_object or args.vendor_object or args.nvdata_object or args.ext4_object:
        mode = [(args.hci_object, "HciTransport.c"), (args.hci_test_object, "Tests/HciTransportTest.c"),
                (args.dma_object, "BtifDma.c"), (args.vendor_object, "VendorInit.c"),
                (args.nvdata_object, "../MtkNvData/MtkNvData.c"), (args.ext4_object, "../MtkNvData/MtkExt4.c")]
        obj, name = next((path, name) for path, name in mode if path is not None)
        source = here / name
        if args.hci_test_object:
            command += ["/GS-"]
    if source.name in ("Driver.c", "BtifDma.c", "VendorInit.c", "MtkNvData.c", "MtkExt4.c"):
        command += ["/W4", "/WX", "/DNTDDI_VERSION=0x0A000010"]
    command += ["/Tc" + str(source), "/Fo" + str(obj.resolve())]
    subprocess.run(command, check=True)
    print(f"{source.name}: WDK ARM64 object compile passed")
