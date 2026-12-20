#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build, sign and index the WoaUpdate driver set in one run, on the Mac.

Every package is built on the OrbStack builder from the current checkout, then
all of them are signed at once by Windows/Tools/signing/sign-hvf.py (offline
WinPE under QEMU HVF) with the test CA the tablet already trusts. The result is
<out>/WoaUpdate with Files.sha256, checked by index-update.py. With --tablet the
set is copied to the tablet's shared partition and checked there.

  python3 Windows/Setup/build-signed-update.py --name t70-woaupdate-20261221 \\
      --iso ~/Downloads/Win11_arm64.iso --sign-dir <certs folder> \\
      [--tablet phablet@ubuntu-phablet]

--sign-dir holds T70ROOT.cer, T70TEST.cer, T70TEST.pfx, T70TEST.pass and tools/
(signtool.exe, makecat.exe, import-test-cert.exe). It stays outside the
repository, the USB stick and the tablet. <out> is ~/out/<name> on the builder.
The Mali pair (maliwddm, mtkvcu) is not part of this set: it needs the Mesa UMD
bundle from wddm-mali-g52's CI.
"""
import argparse, hashlib, json, re, shlex, shutil, subprocess, sys, tempfile, time
from pathlib import Path

SETUP = Path(__file__).resolve().parent
REPO = SETUP.parents[1]
MOUNT = Path.home() / "OrbStack/builder"

# Build folder: the command, relative to the repository root.
BUILDS = {
    "MtkI2c": ["Windows/build.py"],
    **{t: ["Windows/build.py", "--" + t] for t in (
        "sd", "cpu", "thermal", "buttons", "battery", "usb", "usb-connector", "gpio",
        "himax", "ufs", "ufs-power", "spm", "pmic-wake")},
    "MtkMdm": ["Windows/MtkWwan/build-mdm.py"],
    "MtkAudio": ["Windows/MtkAudio/build.py"],
    "MtkConn": ["Windows/MtkConn/build.py"],
    "MtkWlan": ["Windows/MtkWlan/build.py"],
    "MtkBtif": ["Windows/MtkBtif/build.py", "--prototype"],
    "MtkSensors": ["Windows/MtkSensors/build.py"],
    "MtkFm": ["Windows/MtkFm/build.py"],
    "MtkCamera": ["Windows/MtkCamera/build.py"],
}
# Package: its build folder, and an INF taken from the repository instead.
PACKAGES = {
    "MtkI2c": ("MtkI2c", None), "MtkSd": ("sd", None), "MtkCpu": ("cpu", None),
    "MtkThermal": ("thermal", None), "MtkButtons": ("buttons", None),
    "MtkBattery": ("battery", None), "MtkUsb": ("usb", None),
    "MtkUsbUrsHost": ("usb", "Windows/MtkUsb/MtkUsbUrsHost.inf"),
    "MtkUsbConnector": ("usb-connector", None), "MtkGpio": ("gpio", None),
    "HimaxTouch": ("himax", None), "MtkUfs": ("ufs", None), "MtkUfsPower": ("ufs-power", None),
    "MtkSpm": ("spm", None), "MtkPmicWake": ("pmic-wake", None), "MtkMdm": ("MtkMdm", None),
    "MtkAudio": ("MtkAudio/package", None), "MtkConn": ("MtkConn", None),
    "MtkWlan": ("MtkWlan", None), "MtkBtif": ("MtkBtif", None),
    "MtkSensors": ("MtkSensors", None), "MtkFm": ("MtkFm", None),
    "MtkCameraHub": ("MtkCamera/MtkCameraHub", None), "MtkCamera": ("MtkCamera/MtkCamera", None),
}
TEMPLATE = ("Install.cmd", "README.md", "Remove-Old.ps1", "Stage-Set.ps1")


def die(message):
    sys.exit("build-signed-update: " + message)


def on_builder(path):
    return "/" + Path(path).resolve().relative_to(MOUNT).as_posix()


def builder(command, log=None):
    result = subprocess.run(["orb", "-m", "builder", "bash", "-lc", command],
                            text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if log:
        log.write_text(result.stdout)
    return result


def inf_text(path):
    data = path.read_bytes()
    if data[:2] in (b"\xff\xfe", b"\xfe\xff"):
        return data.decode("utf-16")
    return data.decode("utf-8-sig", errors="replace")


def listed_files(inf):
    files, section = set(), None
    for raw in inf_text(inf).splitlines():
        line = raw.split(";")[0].strip()
        header = re.match(r"\[(.+)\]$", line)
        if header:
            section = header.group(1).lower()
        elif section and section.startswith("sourcedisksfiles") and "=" in line:
            files.add(line.split("=")[0].strip())
    return sorted(files)


def build(out, python, stock):
    repo = on_builder(REPO)
    # The AW88261 amplifiers play only with their register profile: the stock
    # driver loads it with request_firmware("aw882xx_acf.bin") (aw882xx.c).
    # The audio build stages the stock file and checks its SHA-256.
    extra = {"MtkAudio": ["--stock-acf", on_builder(stock / "aw882xx_acf.bin")]}
    for folder, argv in BUILDS.items():
        target = out / "build" / folder
        command = f"cd {shlex.quote(repo)} && " + shlex.join(
            [python, *argv, *extra.get(folder, []), "--output-dir", on_builder(target)])
        for _ in range(60):
            result = builder(command, out / "build" / f"{folder}.log")
            if "already holds" not in result.stdout:
                break
            time.sleep(15)
        print(f"build {folder}: rc={result.returncode}", flush=True)
        if result.returncode:
            die(f"{folder} failed; see {out / 'build' / (folder + '.log')}\n"
                + "\n".join(result.stdout.splitlines()[-8:]))


def assemble(out, stock):
    unsigned, versions = out / "unsigned", {}
    for name, (folder, override) in PACKAGES.items():
        source = out / "build" / folder
        if override:
            inf = REPO / override
        else:
            infs = sorted(source.glob("*.inf"))
            if len(infs) != 1:
                die(f"{name}: expected one INF in {source}")
            inf = infs[0]
        target = unsigned / name
        target.mkdir(parents=True)
        shutil.copy2(inf, target / inf.name)
        files = listed_files(inf)
        if not files:
            die(f"{name}: {inf.name} lists no files")
        for file in files:
            found = next((p for p in [source / file, *source.rglob(file), stock / file]
                          if p.is_file()), None)
            if not found:
                die(f"{name}: {file} is neither built nor in {stock}")
            shutil.copy2(found, target / file)
        version = re.search(r"DriverVer\s*=\s*([^\s;]+)", inf_text(inf))
        versions[name] = version.group(1) if version else None
    return versions


def sign(out, iso, sign_dir):
    signed = out / "signed"
    with tempfile.TemporaryDirectory(prefix="t70-sign-") as temporary:
        with (out / "sign.log").open("w") as log:
            result = subprocess.run(
                [sys.executable, REPO / "Windows/Tools/signing/sign-hvf.py",
                 "--iso", iso, "--helper-kit", SETUP, "--drivers-in", out / "unsigned",
                 "--drivers", *PACKAGES, "--tools", sign_dir / "tools", "--certs", sign_dir,
                 "--work", Path(temporary) / "work", "--out-signed", signed],
                stdout=log, stderr=subprocess.STDOUT)
    text = (out / "sign.log").read_text(errors="replace")
    if result.returncode or "SIGNED_DRIVERS_READY" not in text:
        die(f"signing failed; see {out / 'sign.log'}")
    for name in PACKAGES:
        if len(list((signed / name).glob("*.cat"))) != 1:
            die(f"{name}: no catalog after signing")
    return signed


def kit(out, signed):
    update = out / "WoaUpdate"
    (update / "Certs").mkdir(parents=True)
    for name in TEMPLATE:
        shutil.copy2(SETUP / "WoaUpdate" / name, update / name)
    (update / "Remove.txt").write_bytes(b"")
    for name in ("T70Pro-Setup-Test-CA.cer", "T70Pro-Setup-Test-Publisher.cer"):
        shutil.copy2(signed / name, update / "Certs" / name)
    for name in PACKAGES:
        shutil.copytree(signed / name, update / "Drivers" / name)
    index = [sys.executable, "-I", "-B", SETUP / "index-update.py", update]
    for argv in (index, index + ["--check"]):
        result = subprocess.run(argv, text=True, capture_output=True)
        if result.returncode:
            die("index-update.py: " + (result.stderr or result.stdout).strip())
    print(result.stdout.strip().splitlines()[-1], flush=True)
    return update


def tablet(update, host, folder):
    remote = (
        'P=$(printf "%b" "$(findmnt -rn -S /dev/mmcblk0p4 -o TARGET | grep -v hostfs | head -1)"); '
        f'D="$P/{folder}"; [ -n "$P" ] && [ ! -e "$D" ] && mkdir "$D" && '
        'tar --no-same-owner --no-same-permissions -xf - -C "$D" && sync && cd "$D" && '
        'tr -d "\\r" < Files.sha256 | sha256sum -c --quiet && echo "$D"')
    packer = subprocess.Popen(["tar", "--no-xattrs", "-C", update, "-cf", "-", "."],
                              stdout=subprocess.PIPE, env={"COPYFILE_DISABLE": "1", "PATH": "/usr/bin:/bin"})
    result = subprocess.run(["ssh", "-o", "BatchMode=yes", host, remote], stdin=packer.stdout,
                            text=True, capture_output=True)
    packer.stdout.close()
    if packer.wait() or result.returncode:
        die("copy to the tablet failed: " + (result.stderr or result.stdout).strip())
    print("on the tablet, verified: " + result.stdout.strip(), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--name", required=True, help="new ~/out/<name> folder on the builder")
    parser.add_argument("--iso", required=True, type=Path, help="Windows 11 ARM64 ISO for the signing WinPE")
    parser.add_argument("--sign-dir", required=True, type=Path, help="test CA folder, outside the repository")
    parser.add_argument("--builder-python", default=str(Path(on_builder(REPO)).parent / ".venv/bin/python"))
    parser.add_argument("--stock-firmware", type=Path,
                        default=REPO.parent / "analysis/stock-binaries/vendor_a_firmware",
                        help="stock vendor firmware for files the INFs list but no build makes "
                             "(FM patches, the speaker amplifier profile)")
    parser.add_argument("--tablet", help="ssh destination; copy the set to its shared partition")
    args = parser.parse_args()
    if not re.fullmatch(r"[A-Za-z0-9._-]+", args.name):
        parser.error("--name must be a plain folder name")
    home = builder("echo $HOME").stdout.strip()
    out = MOUNT / home.lstrip("/") / "out" / args.name
    if out.exists():
        parser.error(f"{out} exists")
    for path in (args.iso, args.sign_dir / "T70TEST.pfx", args.sign_dir / "tools/signtool.exe"):
        if not path.is_file():
            parser.error(f"missing {path}")
    head = subprocess.run(["git", "-c", "core.fsmonitor=false", "-C", REPO, "rev-parse", "HEAD"],
                          text=True, capture_output=True).stdout.strip()
    # Windows/ is its own repository (a Mu-Silicium submodule): its commit
    # too. Mu-Silicium's status lists the submodule when it differs.
    windows = subprocess.run(["git", "-c", "core.fsmonitor=false", "-C", SETUP.parent, "rev-parse", "HEAD"],
                             text=True, capture_output=True).stdout.strip()
    dirty = bool(subprocess.run(["git", "-c", "core.fsmonitor=false", "-C", REPO, "status", "--porcelain"],
                                text=True, capture_output=True).stdout.strip())
    stock = args.stock_firmware.resolve()
    if not (stock / "aw882xx_acf.bin").is_file():
        parser.error(f"missing {stock / 'aw882xx_acf.bin'}")
    (out / "build").mkdir(parents=True)
    build(out, args.builder_python, stock)
    versions = assemble(out, stock)
    update = kit(out, sign(out, args.iso.resolve(), args.sign_dir.resolve()))
    report = {"commit": head, "windows_commit": windows, "uncommitted_changes": dirty, "packages": versions,
              "files_sha256": hashlib.sha256((update / "Files.sha256").read_bytes()).hexdigest()}
    (out / "build-report.json").write_text(json.dumps(report, indent=2) + "\n")
    for name in ("build", "unsigned", "signed", "sign.log"):
        path = out / name
        shutil.rmtree(path) if path.is_dir() else path.unlink()
    print(f"ready: {update}", flush=True)
    if args.tablet:
        tablet(update, args.tablet, "T70Pro-WoaUpdate-" + args.name.removeprefix("t70-woaupdate-"))


if __name__ == "__main__":
    main()
