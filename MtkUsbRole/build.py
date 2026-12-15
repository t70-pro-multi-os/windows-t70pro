#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build and verify the T70 Pro URS client with the pinned ARM64 WDK."""
import argparse
import json
import re
import shutil
import sys
import tempfile
from pathlib import Path

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "MtkCamera"))
import wdk  # noqa: E402


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output-dir", type=Path, required=True)
    parser.add_argument("--test", action="store_true", help="run the native lease and platform tests")
    args = parser.parse_args()
    if args.output_dir.exists():
        parser.error("--output-dir must be new")
    usb = HERE.parent / "MtkUsb"
    includes = wdk.ROOT / "Silicon/MediaTek/MediaTekPkg/Include"
    library = includes.parent / "Library/MusbHostCoreLib"
    platform = library / "MtkMusbPlatformCore.c"
    phy = library / "MtkUsbPhyCore.c"
    role_core = usb / "RoleCore.c"
    sources = [HERE / "Driver.c", HERE / "RoleBoard.c", HERE / "RoleLease.c",
               role_core, platform, phy]
    inputs = [*sources, HERE / "RoleBoard.h", HERE / "RoleLease.h", HERE / "HostPeer.h",
              HERE / "MtkUsbRole.inf.in", Path(__file__).resolve(), usb / "RoleCore.h",
              usb / "FunctionCore.h", HERE.parent / "MtkUsbFunction/Peer.h",
              includes / "MtkTypecRolePortInterface.h", includes / "MtkTypecDevicePortInterface.h",
              includes / "Library/MtkUsbPhyCore.h", includes / "Library/MtkMusbPlatformCore.h",
              includes / "Library/MtkUsbHubCore.h", HERE.parent / "MtkGpio/OutputReadyInterface.h"]
    if args.test:
        inputs.extend([HERE / "RoleLeaseTest.c", usb / "RoleCoreTest.c"])
    source_hashes = {str(p): wdk.sha256(p) for p in inputs}
    urs_headers = wdk.WDK / f"Include/{wdk.VERSION}/km/urs/1.0"
    urs_stub = wdk.KM / "urs/1.0/UrsCxStub.lib"

    with tempfile.TemporaryDirectory(prefix="mtk-usb-role-") as tmp:
        work = Path(tmp)
        objects = wdk.compile_kernel(work, sources, extra=[
            "/I" + str(usb), "/imsvc" + str(urs_headers)])
        image = work / "MtkUsbRole.sys"
        link_map = wdk.link_driver(work, objects, image, kmdf=True, libraries=[urs_stub])
        evidence = wdk.verify_image(image, link_map, kmdf=True,
                                    required_imports=("WdfVersionBindClass", "WdfVersionUnbindClass"))
        if not re.search(r"\b_UrsCx_BIND_INFO\b", link_map.read_text(errors="replace")):
            raise SystemExit("URS 1.0 class binding missing from the ARM64 image")
        evidence["urs_class_binding"] = "_UrsCx_BIND_INFO"
        if args.test:
            lease = wdk.host_test(work, "role-lease-test", [HERE / "RoleLease.c", HERE / "RoleLeaseTest.c"])
            core = wdk.host_test(work, "role-platform-test", [role_core, usb / "RoleCoreTest.c", platform, phy],
                                 flags=["-I", str(includes)])
            evidence["native_tests"] = {"lease": lease, "platform": core}
            print(lease)
            print(core)
        if any(wdk.sha256(p) != source_hashes[str(p)] for p in inputs):
            raise SystemExit("Role sources changed during the build")
        evidence["scope"] = "Unsigned ARM64 URS board client; physical PnP and controller handoff untested."
        evidence["source_sha256"] = source_hashes
        evidence["driver_sha256"] = wdk.sha256(image)
        evidence["driver_bytes"] = image.stat().st_size
        args.output_dir.mkdir(parents=True)
        for artifact in (image, link_map, HERE / "MtkUsbRole.inf.in"):
            shutil.copyfile(artifact, args.output_dir / artifact.name)
        (args.output_dir / "verification.json").write_text(json.dumps(evidence, indent=2) + "\n")
        print(f"{image.name}: {evidence['driver_bytes']} bytes; sha256 {evidence['driver_sha256']}")


if __name__ == "__main__":
    main()
