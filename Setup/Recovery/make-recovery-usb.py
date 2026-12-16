#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Prepare the signed, one-use USB driver recovery files for a specific Windows volume."""
import argparse
import importlib.util
import re
import secrets
import shutil
import struct
import subprocess
import tempfile
import uuid
from pathlib import Path

HERE = Path(__file__).resolve().parent


def add(source, destination):
    if any(c in str(source) for c in ('"', "\r", "\n")):
        raise ValueError(f"unsupported WIM source path: {source}")
    return f'add "{source}" "{destination}"\n'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--iso", type=Path, required=True)
    parser.add_argument("--recovery", type=Path, required=True)
    parser.add_argument("--target-check", type=Path, required=True)
    parser.add_argument("--partition-guid", type=uuid.UUID, required=True)
    parser.add_argument("--ntfs-serial", required=True, help="16 hexadecimal digits")
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    out = args.out.resolve()
    recovery = args.recovery.resolve()
    checker = args.target_check.resolve()
    if out.exists():
        parser.error("choose a new output folder")
    serial = args.ntfs_serial.lower().removeprefix("0x")
    if args.partition_guid.int == 0 or not re.fullmatch(r"[0-9a-f]{16}", serial) or int(serial, 16) == 0:
        parser.error("supply the GPT partition ID and full NTFS volume serial of the Windows target")
    pe = checker.read_bytes()
    start = struct.unpack_from("<I", pe, 60)[0] if len(pe) >= 64 else len(pe)
    if pe[:2] != b"MZ" or pe[start:start+6] != b"PE\0\0\x64\xaa":
        parser.error("the target checker is not a native ARM64 executable")

    spec = importlib.util.spec_from_file_location("setup_media", HERE.parent / "make-usb.py")
    media = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(media)
    recorded = {}
    for line in (recovery / "repair-sha256.txt").read_text().splitlines():
        digest, name = line.split(None, 1)
        recorded[name] = digest
    for name in ("boot.wim", "boot.sdi"):
        if media.sha256(recovery / name) != recorded.get(name):
            parser.error(f"the recovery checksum is invalid for {name}")

    out.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".t70-usb-recovery-", dir=out.parent) as tmp:
        work = Path(tmp)
        result = work / "result"
        iso_mount = work / "iso"
        iso_mount.mkdir()
        detach = media.attach_iso(args.iso.resolve(), iso_mount)
        try:
            media.check_iso(iso_mount)
            loader = media.find(iso_mount, "efi/boot/bootaa64.efi")
            boot = result / "EFI/Boot"
            boot.mkdir(parents=True)
            shutil.copyfile(loader, boot / "BOOTAA64.EFI")
            assert media.sha256(loader) == media.sha256(boot / "BOOTAA64.EFI")
            microsoft = media.find(iso_mount, "efi/microsoft/boot")
            destination = result / "EFI/Microsoft/Boot"
            # The removable-path Microsoft loader is the only EFI application
            # on this USB. Keep its BCD, fonts, and resources beside it.
            other_loaders = {path.relative_to(microsoft).as_posix().lower()
                             for path in microsoft.rglob("*") if path.suffix.lower() == ".efi"}
            media.copy_tree(microsoft, destination, other_loaders)
            bcd = media.find(destination, "BCD")
            edited, _, _ = media.reghive.bcd_testsigning(bcd.read_bytes())
            bcd.write_bytes(edited)
        finally:
            detach()

        (result / "boot").mkdir()
        (result / "sources").mkdir()
        shutil.copyfile(recovery / "boot.sdi", result / "boot/boot.sdi")
        wim = result / "sources/boot.wim"
        shutil.copyfile(recovery / "boot.wim", wim)

        arm = work / "usb-arm.tag"
        arm.write_bytes(secrets.token_hex(16).encode("ascii") + b"\r\n")
        identity = work / "usb-target.bin"
        identity.write_bytes(args.partition_guid.bytes_le + struct.pack("<Q", int(serial, 16)))
        launcher = work / "WoaDriverRepair.cmd"
        launcher.write_bytes((HERE / launcher.name).read_text().replace("\n", "\r\n").encode("ascii"))
        update = [add(arm, "/WOA/usb-arm.tag"), add(identity, "/WOA/usb-target.bin"),
                  add(checker, "/WOA/WoaCheckRepairTarget.exe"), add(launcher, "/WOA/WoaDriverRepair.cmd")]
        subprocess.run(["wimlib-imagex", "update", wim, "1"], text=True, input="".join(update), check=True)
        subprocess.run(["wimlib-imagex", "verify", wim], check=True)
        marker = result / "T70DriverRecovery"
        marker.mkdir()
        shutil.copyfile(arm, marker / "usb.pending")
        (result / "README.txt").write_text(
            "T70 Pro ARM64 driver recovery USB\n\n"
            "Copy this folder's contents to the root of an empty FAT32 USB drive.\n"
            "Choose that drive once in the UEFI boot menu. Driver recovery selects the\n"
            "Windows volume configured below, checks its state, and services its driver store.\n"
            "It consumes this USB boot entry and then restarts into the usual boot order.\n"
            "If the Windows volume is missing or hibernated, recovery powers off.\n"
            "Copy these files again to rearm the USB for a later run.\n\n"
            f"Windows GPT partition ID {args.partition_guid}\nNTFS serial {serial}\n",
            encoding="utf-8",
        )
        result.rename(out)
    print(out)


if __name__ == "__main__":
    main()
