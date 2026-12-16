#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the driver-only recovery WinPE from the serviced T70 Setup WIM."""
import argparse
import hashlib
import shutil
import struct
import subprocess
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent


def wimlib(*args):
    return subprocess.run(["wimlib-imagex", *map(str, args)], check=True,
                          stdout=subprocess.PIPE, text=True).stdout


def text_file(source, destination):
    destination.write_bytes(source.read_text().replace("\n", "\r\n").encode("ascii"))


def add(src, dst):
    if any(c in str(src) for c in ('"', "\r", "\n")):
        raise ValueError(f"unsupported WIM source path: {src}")
    return f'add "{src}" "{dst}"\n'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--setup-wim", type=Path, required=True)
    parser.add_argument("--boot-sdi", type=Path, required=True)
    parser.add_argument("--target-check", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    out = args.out.resolve()
    if out.exists():
        parser.error("choose a new output folder")
    tree = wimlib("dir", args.setup_wim, 2).lower().splitlines()
    for path in ("/windows/system32/boot/winload.efi", "/windows/system32/dism.exe",
                 "/windows/system32/wpeinit.exe", "/woa/driver-versions.txt", "/woa/trust-os.reg"):
        if path not in tree:
            parser.error(f"the serviced Setup image is missing {path}")
    pe = args.target_check.read_bytes()
    if pe[:2] != b"MZ" or len(pe) < 64:
        parser.error("the target check is not a PE binary")
    start = struct.unpack_from("<I", pe, 60)[0]
    if pe[start:start+6] != b"PE\0\0\x64\xaa":
        parser.error("the target check is not Windows ARM64")

    out.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".t70-recovery-", dir=out.parent) as tmp:
        work = Path(tmp)
        result = work / "result"
        result.mkdir()
        wim = result / "boot.wim"
        wimlib("export", args.setup_wim, 2, wim, "--boot")
        text_file(HERE / "repair.tag", result / "repair.tag")
        shutil.copyfile(args.boot_sdi, result / "boot.sdi")
        for name in ("Start-DriverRecovery.cmd", "SetRepairBoot.cmd", "Schedule-DriverRecovery.ps1"):
            text_file(HERE / name, result / name)
        shutil.copyfile(HERE / "README.md", result / "README.md")

        updates = [add(args.target_check.resolve(), "/WOA/WoaCheckRepairTarget.exe"),
                   add(result / "repair.tag", "/WOA/repair.tag")]
        for source, destination in [
            (HERE.parent / "WoaSetup.cmd", "/WOA/WoaSetup.cmd"),
            (HERE / "WoaDriverRepair.cmd", "/WOA/WoaDriverRepair.cmd"),
            (HERE / "winpeshl.ini", "/Windows/System32/winpeshl.ini"),
        ]:
            local = work / source.name
            text_file(source, local)
            updates.append(add(local, destination))
        subprocess.run(["wimlib-imagex", "update", str(wim), "1"],
                       input="".join(updates), check=True, text=True)
        wimlib("verify", wim)
        files = ("boot.wim", "boot.sdi", "repair.tag", "SetRepairBoot.cmd")
        with (result / "repair-sha256.txt").open("w") as sums:
            for name in files:
                with (result / name).open("rb") as stream:
                    sums.write(f"{hashlib.file_digest(stream, 'sha256').hexdigest()}  {name}\n")
        result.rename(out)
    print(out)


if __name__ == "__main__":
    main()
