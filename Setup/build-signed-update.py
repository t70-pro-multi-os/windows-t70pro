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
The GNSS package takes libmnl.so and MNL_Config.xml from the stock vendor image
(--stock-vendor, checked by SHA-256 in stage-gnss-package.py).
The graphics pair (maliwddm and mtkvcu) is built from the wddm-mali-g52 submodule
with the Mesa inputs in ~/out/mesa-umd and ~/work/mesa-umd (its RECOVERY.md), under
the next unused build number or --gpu-build. --gpu-drivers takes a directory with
both packages instead: one build or the hardware-tested display 114 and VCU 117
pair. No full set is made without them. The display's source.json goes into
Set.txt and the report.
With --graphics-only the set is these two packages alone, for a Windows that
has the other drivers.
Use --sd-protection for an existing SD installation. It builds just the UFS
and TPM NV drivers without needing any stock firmware files.
Use --with-systimer to include the always-on timer HAL extension. It needs
T70HALROOT.cer, T70HALEXT.cer, T70HALEXT.pfx and T70HALEXT.pass in --sign-dir.
"""
import argparse, hashlib, json, re, runpy, shlex, shutil, subprocess, sys, tempfile, time
from pathlib import Path

SETUP = Path(__file__).resolve().parent
REPO = SETUP.parents[1]
MOUNT = Path.home() / "OrbStack/builder"
INDEX = runpy.run_path(str(SETUP / "index-update.py"))

# Build folder: the command, relative to the repository root.
BUILDS = {
    "MtkI2c": ["Windows/build.py"],
    **{t: ["Windows/build.py", "--" + t] for t in (
        "sd", "cpu", "thermal", "buttons", "battery", "usb", "usb-connector", "gpio",
        "himax", "ufs", "ufs-power", "spm", "pmic-wake", "tpm-nv", "systimer")},
    "MtkMdm": ["Windows/MtkWwan/build-mdm.py"],
    "MtkAudio": ["Windows/MtkAudio/build.py"],
    "MtkConn": ["Windows/MtkConn/build.py"],
    "MtkWlan": ["Windows/MtkWlan/build.py"],
    "MtkBtif": ["Windows/MtkBtif/build.py", "--prototype"],
    "MtkSensors": ["Windows/MtkSensors/build.py"],
    "MtkFm": ["Windows/MtkFm/build.py"],
    "MtkGnss": ["Windows/MtkGnss/build.py"],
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
    "MtkMdmNet": ("MtkMdm/MtkMdmNet", None),
    "MtkAudio": ("MtkAudio/package", None), "MtkConn": ("MtkConn", None),
    "MtkWlan": ("MtkWlan", None), "MtkBtif": ("MtkBtif", None),
    "MtkSensors": ("MtkSensors", None), "MtkFm": ("MtkFm", None),
    "MtkGnss": ("MtkGnss-package", None),
    "MtkCameraHub": ("MtkCamera/MtkCameraHub", None), "MtkCamera": ("MtkCamera/MtkCamera", None),
    "EmuTpmNv": ("tpm-nv", None),
}
# The INFs of the checkout that this set leaves out, and why.
EXCLUDED = {
    "MtkSdFilter": "optional disk filter for SD transfer sizes, installed by hand (MtkSd/README.md)",
    "MtkSystTimer": "optional HAL extension selected by --with-systimer",
    "MtkUsbMtpFunction": "installed with its responder T70UsbMtp.exe by the release kit "
                         "(make-kit.py check_mtp_package)",
    "MtkDisplay": "GPU0 takes one driver, maliwddm of wddm-mali-g52 or this one (index-update.py "
                  "build_index); the graphics track decides",
    "MtkWwan": "the HANA6797/HANA6798 miniport (build.py --wwan-driver) is in no set since m; the set's "
               "modem driver is MtkMdm of the same folder; the modem track decides",
}
SYSTIMER_CERTS = ("T70HALROOT.cer", "T70HALEXT.cer")
SHIPPED = SETUP / "shipped-versions.json"
GPU_IDS = {"maliwddm": "HANA678E", "mtkvcu": "HANA67C8"}
GPU_REPO = SETUP.parent / "wddm-mali-g52"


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


def driver_version(inf):
    version = re.search(r"(?im)^\s*DriverVer\s*=\s*([^,\n]+,\s*\d+(?:\.\d+){3})\s*$",
                        inf_text(inf))
    return version.group(1).replace(" ", "") if version else None


def inf_sections(inf):
    """Section name in lower case -> its lines without comments."""
    sections, lines = {}, None
    for raw in inf_text(inf).splitlines():
        line = raw.split(";")[0].strip()
        header = re.match(r"\[(.+)\]$", line)
        if header:
            lines = sections.setdefault(header.group(1).strip().lower(), [])
        elif line and lines is not None:
            lines.append(line)
    return sections


def directives(lines, name):
    return [line.split("=", 1)[1].strip() for line in lines
            if "=" in line and line.split("=")[0].strip().lower() == name]


def check_package(name, inf):
    """What a package needs before it can be signed: a file of a signed package has a
    SourceDisksFiles entry and a CopyFiles directive (MSDN "INF SourceDisksFiles Section",
    "Inf2Cat"), and a UMDF driver its service directives (MSDN "Specifying WDF Directives
    in INF Files"). The catalog has the name Stage-Set.ps1 looks for."""
    sections = inf_sections(inf)
    if [c.lower() for c in directives(sections.get("version", []), "catalogfile")] != [f"{inf.stem}.cat".lower()]:
        die(f"{name}: {inf.name} needs CatalogFile={inf.stem}.cat")
    listed = {f.lower() for f in listed_files(inf)}
    copied = set()
    for lines in sections.values():
        for value in directives(lines, "copyfiles"):
            for item in (i.strip() for i in value.split(",")):
                if item.startswith("@"):
                    copied.add(item[1:].lower())
                for entry in sections.get(item.lower(), []):
                    fields = [f.strip() for f in entry.split(",")]
                    copied.add((fields[1] if len(fields) > 1 and fields[1] else fields[0]).lower())
    if listed != copied:
        die(f"{name}: {inf.name} lists {sorted(listed - copied)} in SourceDisksFiles without CopyFiles "
            f"and copies {sorted(copied - listed)} without a SourceDisksFiles entry")
    for section, lines in sections.items():
        services = directives(lines, "umdfservice") if section.endswith(".wdf") else []
        if services and len(directives(lines, "umdfserviceorder")) != 1:
            die(f"{name}: [{section}] needs one UmdfServiceOrder")
        for service in services:
            install = sections.get(service.split(",")[-1].strip().lower(), [])
            binary = (directives(install, "servicebinary") or [""])[0].rsplit("\\", 1)[-1].lower()
            if not re.fullmatch(r"2\.\d+", (directives(install, "umdflibraryversion") or [""])[0]) or binary not in listed:
                die(f"{name}: UMDF service {service} needs UmdfLibraryVersion 2.x and a ServiceBinary of the package")


def check_tree():
    """A driver of the checkout that no set carries never reaches the tablet: MtkGnss did not."""
    windows = SETUP.parent
    tracked = subprocess.run(["git", "-c", "core.fsmonitor=false", "-C", windows, "ls-files", "-co",
                              "--exclude-standard", "--", "*.inf"], text=True, capture_output=True, check=True)
    for path in map(Path, tracked.stdout.splitlines()):
        if path.parts[0] in ("Setup", "Tools") or "Tests" in path.parts or not (windows / path).is_file():
            continue
        if path.stem not in PACKAGES and path.stem not in EXCLUDED:
            die(f"Windows/{path} is neither in PACKAGES nor in EXCLUDED: add the package to the set or name the reason")


def content_digest(path):
    """SHA-256 of a PE image without its signature, so a signed file equals its build: the
    checksum, the certificate table entry and the table stay out, as in Authenticode."""
    data = path.read_bytes()
    pe = int.from_bytes(data[0x3c:0x40], "little")
    if data[:2] != b"MZ" or data[pe:pe + 4] != b"PE\0\0":
        die(f"{path} is not a PE image")
    optional = pe + 24
    entry = optional + (112 if data[optional:optional + 2] == b"\x0b\x02" else 96) + 4 * 8
    table = int.from_bytes(data[entry:entry + 4], "little") or len(data)
    body = data[:optional + 64] + data[optional + 68:entry] + data[entry + 8:table]
    return hashlib.sha256(body.rstrip(b"\0")).hexdigest()


def set_versions(drivers):
    """Package -> [DriverVer, {driver binary: content digest}] of a Drivers folder. The
    graphics packages have their own rule (Stage-Set.ps1 Select-Graphics)."""
    return {inf.parent.name: [driver_version(inf), {
                p.name: content_digest(p) for p in sorted(inf.parent.iterdir())
                if p.suffix.lower() in (".sys", ".dll")}]
            for inf in sorted(drivers.glob("*/*.inf")) if inf.parent.name not in GPU_IDS}


def version_key(text):
    month, day, year, version = re.fullmatch(r"(\d+)/(\d+)/(\d+),([\d.]+)", text).groups()
    return (int(year), int(month), int(day)), tuple(map(int, version.split(".")))


def shipped(sets):
    """Package -> {DriverVer: binaries} of everything a set has carried: the record in the
    repository and the sets still in ~/out. Empty binaries: seen on the tablet only."""
    record = json.loads(SHIPPED.read_text())
    for drivers in sorted(sets.glob("*/WoaUpdate/Drivers")):
        for package, (version, binaries) in set_versions(drivers).items():
            record.setdefault(package, {}).setdefault(version, binaries)
    return record


def check_shipped(record, packages):
    """Windows takes the latest DriverVer date, then the highest version (MSDN "How Windows
    Selects Drivers"): a package below the highest one shipped changes nothing on a tablet
    that has it (MtkCpu 0.1.5.3 against the installed 0.1.5.5), and other bytes under a
    shipped DriverVer are a second driver with the same name."""
    for package, (version, binaries) in packages.items():
        known = record.get(package)
        if not known:
            continue
        highest = max(known, key=version_key)
        if version_key(version) < version_key(highest):
            die(f"{package} {version} is older than the shipped {highest}: raise DriverVer in its INF")
        if version == highest and known[highest] != binaries:
            changed = sorted(f for f in binaries if known[highest].get(f) != binaries[f])
            die(f"{package} {version} was shipped with other bytes of {', '.join(changed)}: raise DriverVer in its INF")


def gpu_packages(root):
    packages, revisions = {}, {}
    for name, hid in GPU_IDS.items():
        source = root / name
        inf = source / f"{name}.inf"
        if not inf.is_file() or sorted(source.glob("*.inf")) != [inf]:
            die(f"{source}: expected one {name}.inf")
        content = re.sub(r";[^\n]*", "", inf_text(inf))
        ids = {id.upper() for id in re.findall(r"(?i)ACPI\\([A-Z0-9]+)", content)}
        version = driver_version(inf)
        if ids != {hid} or not version:
            die(f"{inf}: expected the T70 ACPI {hid} binding and a DriverVer")
        revisions[name] = version
        packages[name] = (source, None)
    display, video = revisions["maliwddm"], revisions["mtkvcu"]
    # These versions were tested together on the T70 Pro (MT6789-VIDEO.md).
    validated_pair = (display, video) == ("12/28/2026,1.0.114.0", "12/28/2026,1.0.117.0")
    if display != video and not validated_pair:
        die("maliwddm and mtkvcu need matching DriverVer values or a hardware-tested pair")
    return packages


def next_gpu_build(sets):
    """One above every graphics build number on record, in a set or in the Mesa output."""
    record = json.loads(SHIPPED.read_text())
    versions = [version for name in GPU_IDS for version in record.get(name, {})]
    for name in GPU_IDS:
        for inf in sets.glob(f"*/WoaUpdate/Drivers/{name}/{name}.inf"):
            versions.append(driver_version(inf) or "")
    numbers = [int(m[1]) for m in (re.search(r",\d+\.\d+\.(\d+)\.\d+$", v) for v in versions) if m]
    numbers += [int(m[1]) for m in (re.fullmatch(r"mt6789-(\d+)", p.name)
                                    for p in (sets / "mesa-umd").glob("mt6789-*")) if m]
    return max(numbers, default=0) + 1


def gpu_build(out, python, number):
    """Build and check the graphics pair from the submodule; its folder of packages."""
    if not (GPU_REPO / "tools/build-mt6789-arm64.py").is_file():
        die("wddm-mali-g52 is not checked out: git -C Windows submodule update --init wddm-mali-g52")
    target, toolchain = out / "build/gpu", on_builder(REPO) + "/Windows/Toolchain"
    image = on_builder(target) + "/maliwddm/maliwddm.sys"
    # A Vulkan build of other PanVK inputs than the checkout has is refused there.
    steps = [f"cd {shlex.quote(on_builder(GPU_REPO))}", "mesa=$HOME/out/mesa-umd",
             'python3 -B tools/umd_local.py --work "$HOME/work/mesa-umd" --out "$mesa"',
             f"python3 -B tools/build-mt6789-arm64.py --toolchain {shlex.quote(toolchain)} --build {number} "
             f"--out {shlex.quote(on_builder(target))} --package-dir {shlex.quote(on_builder(target / 'packages'))} "
             '--mesa-bundle "$mesa/inputs/maliwddm-arm64" --local-d3d "$mesa" '
             '--local-vulkan "$mesa/inputs/vulkan-arm64"']
    steps += [shlex.join([python, "-B", f"tests/mt6789-host/verify-{phase}.py", "--wdk", on_builder(target),
                          "--mu", on_builder(REPO), "--image", image,
                          "--report", f"{on_builder(target)}/verify-{phase}.json"]) for phase in ("start", "post")]
    result = builder(" && ".join(steps), out / "build/gpu.log")
    print(f"build wddm-mali-g52 {number}: rc={result.returncode}", flush=True)
    if result.returncode:
        die(f"wddm-mali-g52 failed; see {out / 'build/gpu.log'}\n" + "\n".join(result.stdout.splitlines()[-8:]))
    return target / "packages"


def gpu_source(root):
    """The line for Set.txt from the source.json beside the packages, if there is one."""
    path = root / "source.json"
    if not path.is_file():
        return None
    source = json.loads(path.read_text())
    return (f"Graphics: wddm-mali-g52 {source['commit'][:12]} build {source['build']}"
            + (" with uncommitted changes" if source["dirty"] else "")
            + f", user-mode files {source['user_mode']}")


def sd_packages():
    return {name: PACKAGES[name] for name in ("MtkUfs", "EmuTpmNv")}


def build(out, python, stock, folders=None):
    repo = on_builder(REPO)
    # The AW88261 amplifiers play only with their register profile: the stock
    # driver loads it with request_firmware("aw882xx_acf.bin") (aw882xx.c).
    # The audio build stages the stock file and checks its SHA-256.
    extra = {}
    if folders is None or "MtkAudio" in folders:
        extra["MtkAudio"] = ["--stock-acf", on_builder(stock / "aw882xx_acf.bin")]
    for folder, argv in BUILDS.items():
        if folders is not None and folder not in folders:
            continue
        target = out / "build" / folder
        target.parent.mkdir(parents=True, exist_ok=True)
        if target.exists() or target.is_symlink():
            die(f"{folder} output already exists: {target}")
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


def stage_gnss(out, python, vendor):
    """Add the stock engine files to the built GNSS driver."""
    result = builder(shlex.join([
        python, f"{on_builder(REPO)}/Windows/MtkGnss/stage-gnss-package.py",
        "--report", on_builder(out / "build/MtkGnss/mtkgnss-verification.json"),
        "--vendor-image", on_builder(vendor), "--output", on_builder(out / "build/MtkGnss-package")]),
        out / "build/MtkGnss-package.log")
    if result.returncode:
        die("GNSS package: " + result.stdout.strip())


def assemble(out, stock, packages):
    unsigned, versions = out / "unsigned", {}
    for name, (folder, override) in packages.items():
        source = out / "build" / folder
        if override:
            inf = REPO / override
        else:
            infs = sorted(source.glob("*.inf"))
            if len(infs) != 1:
                die(f"{name}: expected one INF in {source}")
            inf = infs[0]
        if name not in GPU_IDS:
            check_package(name, inf)
        target = unsigned / name
        target.mkdir(parents=True)
        shutil.copy2(inf, target / inf.name)
        files = listed_files(inf)
        if not files:
            die(f"{name}: {inf.name} lists no files")
        for file in files:
            if Path(file).name != file or not re.fullmatch(r"[A-Za-z0-9_.-]+", file):
                die(f"{name}: invalid source file name {file!r}")
            if name in GPU_IDS:
                found = source / file
                if not found.is_file() or found.is_symlink():
                    die(f"{name}: missing package member {file}")
            else:
                found = next((p for p in [source / file, *source.rglob(file), stock / file]
                              if p.is_file()), None)
                if not found:
                    die(f"{name}: {file} is neither built nor in {stock}")
            shutil.copy2(found, target / file)
        versions[name] = driver_version(inf)
    return versions


def sign(out, iso, sign_dir, packages):
    signed = out / "signed"
    with tempfile.TemporaryDirectory(prefix="t70-sign-") as temporary:
        with (out / "sign.log").open("w") as log:
            result = subprocess.run(
                [sys.executable, REPO / "Windows/Tools/signing/sign-hvf.py",
                 "--iso", iso, "--helper-kit", SETUP, "--drivers-in", out / "unsigned",
                 "--drivers", *packages, "--tools", sign_dir / "tools", "--certs", sign_dir,
                 "--work", Path(temporary) / "work", "--out-signed", signed],
                stdout=log, stderr=subprocess.STDOUT)
    text = (out / "sign.log").read_text(errors="replace")
    if result.returncode or "SIGNED_DRIVERS_READY" not in text:
        die(f"signing failed; see {out / 'sign.log'}")
    for name in packages:
        if len(list((signed / name).glob("*.cat"))) != 1:
            die(f"{name}: no catalog after signing")
    return signed


def kit(out, signed, packages, name, details):
    update = out / "WoaUpdate"
    (update / "Certs").mkdir(parents=True)
    certs = ("T70Pro-Setup-Test-CA.cer", "T70Pro-Setup-Test-Publisher.cer")
    if "MtkSystTimer" in packages:
        certs += SYSTIMER_CERTS
    for cert in certs:
        shutil.copy2(signed / cert, update / "Certs" / cert)
    for package in packages:
        shutil.copytree(signed / package, update / "Drivers" / package)
    data, count = INDEX["write_update_files"](update, name, *details)
    print(f"{count} packages, {len(data.splitlines())} verified files", flush=True)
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
    parser.add_argument("--stock-vendor", type=Path,
                        default=REPO.parents[1] / "work/halium-16/vendor/teclast/t70pro/images/vendor.img",
                        help="stock vendor_a erofs image with the GNSS engine files")
    parser.add_argument("--gpu-drivers", type=Path,
                        help="directory containing compatible T70 maliwddm and mtkvcu packages, "
                             "instead of a build of the wddm-mali-g52 submodule")
    parser.add_argument("--gpu-build", type=int,
                        help="build number of the graphics pair, higher than any installed one "
                             "(default: one above the highest known)")
    parser.add_argument("--sd-protection", action="store_true",
                        help="only MtkUfs and EmuTpmNv for Windows already installed on the SD card")
    parser.add_argument("--graphics-only", action="store_true",
                        help="only the graphics packages, for a Windows that has the other drivers")
    parser.add_argument("--with-systimer", action="store_true",
                        help="include MtkSystTimer with its HAL extension test signer")
    parser.add_argument("--tablet", help="ssh destination; copy the set to its shared partition")
    args = parser.parse_args()
    if not re.fullmatch(r"[A-Za-z0-9._-]{1,64}", args.name):
        parser.error("--name must be a plain folder name")
    if args.sd_protection and (args.graphics_only or args.gpu_drivers or args.gpu_build):
        parser.error("--sd-protection only builds the SD protection pair")
    if args.gpu_drivers and args.gpu_build:
        parser.error("--gpu-drivers are built already: --gpu-build does not apply")
    if args.with_systimer and (args.sd_protection or args.graphics_only):
        parser.error("--with-systimer requires a full driver set")
    home = builder("echo $HOME").stdout.strip()
    out = MOUNT / home.lstrip("/") / "out" / args.name
    if out.is_symlink():
        parser.error(f"{out} must be a regular output directory")
    for name in ("build", "unsigned", "signed", "sign.log", "WoaUpdate", "build-report.json"):
        path = out / name
        if path.exists() or path.is_symlink():
            parser.error(f"{path} exists")
    packages, graphics = {} if args.graphics_only else dict(PACKAGES), None
    if args.sd_protection:
        packages = sd_packages()
    if args.with_systimer:
        packages["MtkSystTimer"] = ("systimer/MtkSystTimer", None)
    if args.gpu_drivers:
        gpu_packages(args.gpu_drivers.resolve())    # refused before anything is built
    sign_inputs = ["T70TEST.pfx", "tools/signtool.exe"]
    if args.with_systimer:
        sign_inputs.extend((*SYSTIMER_CERTS, "T70HALEXT.pfx", "T70HALEXT.pass"))
    for path in (args.iso, *(args.sign_dir / name for name in sign_inputs)):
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
    for path in () if args.graphics_only or args.sd_protection else (stock / "aw882xx_acf.bin", args.stock_vendor):
        if not path.is_file():
            parser.error(f"missing {path}")
    if not args.graphics_only and not args.sd_protection:
        check_tree()
    (out / "build").mkdir(parents=True)
    if args.sd_protection:
        build(out, args.builder_python, stock, {folder for folder, _ in packages.values()})
    elif not args.graphics_only:
        folders = BUILDS.keys() if args.with_systimer else BUILDS.keys() - {"systimer"}
        build(out, args.builder_python, stock, folders)
        stage_gnss(out, args.builder_python, args.stock_vendor)
    if not args.sd_protection:
        root = (args.gpu_drivers.resolve() if args.gpu_drivers else
                gpu_build(out, args.builder_python, args.gpu_build or next_gpu_build(out.parent)))
        packages.update(gpu_packages(root))
        graphics = gpu_source(root)
    versions = assemble(out, stock, packages)
    check_shipped(shipped(out.parent), set_versions(out / "unsigned"))
    signed = sign(out, args.iso.resolve(), args.sign_dir.resolve(), packages)
    update = kit(out, signed, packages, args.name, [
        time.strftime("Built: %Y-%m-%d %H:%M %z"),
        f"Source: Mu-Silicium {head[:12]}, Windows {windows[:12]}" + (" with uncommitted changes" if dirty else ""),
        *([graphics] if graphics else [])])
    report = {"commit": head, "windows_commit": windows, "uncommitted_changes": dirty, "graphics": graphics,
              "packages": versions,
              "files_sha256": hashlib.sha256((update / "Files.sha256").read_bytes()).hexdigest()}
    (out / "build-report.json").write_text(json.dumps(report, indent=2) + "\n")
    for name in ("build", "unsigned", "signed", "sign.log"):
        path = out / name
        shutil.rmtree(path) if path.is_dir() else path.unlink()
    record = json.loads(SHIPPED.read_text())
    for package, (version, binaries) in set_versions(update / "Drivers").items():
        record.setdefault(package, {})[version] = binaries
    SHIPPED.write_text(json.dumps(record, indent=1, sort_keys=True) + "\n")
    print(f"ready: {update}\nrecorded in {SHIPPED.relative_to(REPO)}: commit it with this set, "
          "or restore the file when the set is thrown away", flush=True)
    if args.tablet:
        tablet(update, args.tablet, "T70Pro-WoaUpdate-" + args.name.removeprefix("t70-woaupdate-"))


if __name__ == "__main__":
    main()
