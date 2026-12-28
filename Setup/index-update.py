#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Validate and seal one complete WoaUpdate folder, with no old installer."""
import argparse
import hashlib
from pathlib import Path
import re
import shutil


# Standalone self-contained installer only; no extra helper scripts needed.
TEMPLATE = ("Install.cmd",)


BINDINGS = {
    "mtkusb.inf": ("HANA67AC", (0, 3, 11, 4)),
    "mtkbattery.inf": ("HANA67AE", (0, 1, 5, 4)),
    "mtkaudio.inf": ("HANA67AD", (0, 3, 1, 5)),
    "mtkgpio.inf": ("HANA678A", (0, 1, 7, 2)),
    "mtkcamerahub.inf": ("HANA67AB", (0, 1, 1, 1)),
}


PMIC_CLIENT_VERSIONS = {
    "mtkbattery.inf": (0, 1, 6, 24),
    "mtkbuttons.inf": (0, 1, 5, 15),
    "mtkthermal.inf": (0, 1, 6, 5),
    "mtkconn.inf": (0, 1, 16, 26),
    "mtkaudio.inf": (0, 3, 3, 14),
    "mtkpmicwake.inf": (0, 1, 0, 7),
}
PMIC_PROVIDER_VERSION = (0, 1, 2, 13)


AUX_CAMERA_BINDINGS = {
    "mtkcamerahub.inf": ({"HANA67AB", "HANA67AF"}, (0, 1, 3, 1)),
    "mtkcamera.inf": ({"HANA67A9", "HANA67AA", "HANA67B1"}, (0, 1, 0, 2)),
    "mtki2c.inf": ({"HANA6789"}, (0, 1, 4, 4)),
}


def write_set(root, name, *details):
    """Set.txt: the set's name and origin, which Stage-Set.ps1 prints and logs."""
    text = "".join(line + "\r\n" for line in (f"Set: {name}", *details))
    (root / "Set.txt").write_bytes(text.encode("ascii"))
    check_set(root / "Set.txt")


def check_set(path):
    if (path.is_symlink() or not path.is_file()
            or not re.match(rb"Set: [A-Za-z0-9._-]{1,64}\r\n", path.read_bytes())):
        raise ValueError("Set.txt does not name the set")


def build_index(root):
    base = root / "Drivers"
    cert_dirs = [path for path in root.iterdir() if path.name.casefold() == "certs"]
    if len(cert_dirs) != 1 or not base.is_dir() or base.is_symlink():
        raise ValueError("Missing Drivers or unique Certs")
    certs, = cert_dirs
    if not certs.is_dir() or certs.is_symlink():
        raise ValueError("Invalid Certs directory")
    files = [root / "Set.txt"]
    for legacy in ("Remove-Old.ps1", "Remove.txt"):
        if (root / legacy).exists():
            files.append(root / legacy)
    check_set(root / "Set.txt")
    expected = {"T70Pro-Setup-Test-CA.cer", "T70Pro-Setup-Test-Publisher.cer"}
    if (base / "MtkSystTimer" / "MtkSystTimer.inf").is_file():
        expected.update({"T70HALROOT.cer", "T70HALEXT.cer"})
    if {p.name for p in certs.iterdir()} != expected:
        raise ValueError("Unexpected certificate set")
    files.extend(certs.iterdir())
    seen = {}
    camera_bindings = {}
    modem_bindings = {}
    pmic_versions = {}
    gpu_drivers = []
    count = 0
    for package in sorted(base.iterdir()):
        if not package.is_dir() or package.is_symlink() or not re.fullmatch(r"[a-zA-Z0-9_-]+", package.name):
            raise ValueError(f"Invalid package folder {package.name}")
        group = list(package.iterdir())
        exts = [p.suffix.lower() for p in group]
        if exts.count(".inf") != 1 or exts.count(".cat") != 1:
            raise ValueError(f"Incomplete package {package.name}")
        inf = next(p for p in group if p.suffix.lower() == ".inf")
        cat = next(p for p in group if p.suffix.lower() == ".cat")
        mtp = inf.name.casefold() == "mtkusbmtpfunction.inf"
        if mtp:
            import runpy
            kit = runpy.run_path(str(Path(__file__).with_name("make-kit.py")))
            try:
                kit["check_mtp_package"](inf)
            except SystemExit as error:
                raise ValueError(str(error)) from None
        elif not {".sys", ".dll"}.intersection(exts):
            raise ValueError(f"Incomplete package {package.name}")
        raw_inf = inf.read_bytes()
        text = raw_inf.decode("utf-16" if raw_inf.startswith((b"\xff\xfe", b"\xfe\xff")) else "utf-8-sig")
        text = "\n".join(text.splitlines())
        catalog = re.search(r"^CatalogFile\s*=\s*(\S+)", text, re.M | re.I)
        if (not catalog or cat.name.casefold() != catalog[1].casefold() or
                cat.stem.casefold() != inf.stem.casefold()):
            raise ValueError(f"Catalog mismatch for {inf.name}")
        # Keep each controller paired with the revision advertised in ACPI.
        # No compatible ID may select the previous output or audio path.
        name = inf.name.casefold()
        if name in BINDINGS:
            device, minimum = BINDINGS[name]
            content = re.sub(r";[^\n]*", "", text)
            ids = sorted(x.upper() for x in re.findall(r"(?i)ACPI\\([A-Z0-9]+)", content))
            model_ids = re.findall(
                r"(?im)^[ \t]*%[^%\n]+%[ \t]*=[ \t]*Install[ \t]*,[ \t]*ACPI\\([A-Z0-9]+)[ \t]*$",
                content)
            allowed_ids = ([device], ["HANA67AB", "HANA67AF"]) if name == "mtkcamerahub.inf" else ([device],)
            if ids not in allowed_ids or sorted(x.upper() for x in model_ids) != ids:
                raise ValueError(f"Incompatible hardware ID for {inf.name}")
            version = re.search(r"(?im)^\s*DriverVer\s*=\s*[^,\n]+,\s*(\d+\.\d+\.\d+\.\d+)\s*$", content)
            if not version or tuple(map(int, version[1].split("."))) < minimum:
                raise ValueError(f"Unsupported driver version for {inf.name}")
        if name in AUX_CAMERA_BINDINGS:
            content = re.sub(r";[^\n]*", "", text)
            ids = {x.upper() for x in re.findall(r"(?i)ACPI\\([A-Z0-9]+)", content)}
            version = re.search(r"(?im)^\s*DriverVer\s*=\s*[^,\n]+,\s*(\d+\.\d+\.\d+\.\d+)\s*$", content)
            camera_bindings[name] = (ids, tuple(map(int, version[1].split("."))) if version else ())
        if name in {"mtkmdm.inf", "mtkmdmnet.inf"}:
            rows = re.findall(r"(?im)^\s*%[^%\n]+%\s*=\s*Install\s*,\s*([^,;\s]+)\s*(?:;.*)?$", text)
            ver = re.search(r"(?im)^\s*DriverVer\s*=\s*([^,\n]+),\s*(\d+\.\d+\.\d+\.\d+)\s*$", text)
            modem_bindings[name] = (sorted(row.upper() for row in rows), ver.groups() if ver else ())
        if name in PMIC_CLIENT_VERSIONS or name in {"mtkspm.inf", "mtkmdm.inf", "mtksensors.inf"}:
            version = re.search(r"(?im)^\s*DriverVer\s*=\s*[^,\n]+,\s*(\d+\.\d+\.\d+\.\d+)\s*$", text)
            pmic_versions[name] = tuple(map(int, version[1].split("."))) if version else ()
        if re.search(r"(?im)^[^;\n]*ACPI\\HANA678E\b", text):
            gpu_drivers.append(name)
        graphics = name == "maliwddm.inf"
        if graphics:
            sources = re.search(r"^\[SourceDisksFiles\]\s*(.*?)(?=^\[|\Z)",
                                text, re.I | re.S | re.M)
            expected = set()
            if sources:
                expected = {line.partition("=")[0].strip().lower()
                            for line in sources[1].splitlines() if "=" in line.split(";",1)[0]}
            actual = {p.name.casefold() for p in group if p != inf and p != cat}
            if not expected or actual != expected:
                raise ValueError("Incomplete GPU payload or undeclared file")
        count += 1
        for path in group:
            suffixes = "inf|sys|cat|dll|bin" + ("|json|man" if graphics else "")
            engine_file = (inf.name.casefold() == "mtkgnss.inf" and package.name.casefold() == "mtkgnss"
                           and path.name.casefold() in {"libmnl.so", "mnl_config.xml"})
            mtp_file = mtp and path.name.casefold() == "t70usbmtp.exe"
            if not (engine_file or mtp_file) and not re.fullmatch(r"[a-zA-Z0-9_.-]+\.(" + suffixes + ")", path.name, re.I):
                raise ValueError(f"Unexpected driver file {path.name}")
            if path.is_symlink() or not path.is_file():
                raise ValueError(f"Not a regular input file: {path.name}")
            name = path.name.casefold()
            previous = seen.get(name)
            if previous is None:
                seen[name] = path
            else:
                paired_host = name == "mtkusb.sys" and {
                    package.name.casefold(), previous.parent.name.casefold()
                } == {"mtkusb", "mtkusburshost"}
                if not (path.suffix.lower() == ".bin" or paired_host) or path.read_bytes() != previous.read_bytes():
                    raise ValueError(f"Filename collision in a single set: {path.name}")
            files.append(path)
    # A graphics set is the display and the video driver of one build, for a
    # Windows that has the other drivers.
    infs = {name for name in seen if name.endswith(".inf")}
    graphics_only = infs == {"maliwddm.inf", "mtkvcu.inf"}
    sd_protection = infs == {"mtkufs.inf", "emutpmnv.inf"}
    if sd_protection:
        for stem in ("mtkufs", "emutpmnv"):
            if stem + ".sys" not in seen or seen[stem + ".sys"].parent != seen[stem + ".inf"].parent:
                raise ValueError(f"{stem}: missing matching driver binary")
    # This update applies to an existing Windows installation with the base
    # drivers present. Keep the camera pair and I2C compatibility checks below.
    camera_gnss_update = infs == {"mtkcamera.inf", "mtkcamerahub.inf", "mtki2c.inf", "mtkgnss.inf"}
    if not graphics_only and not sd_protection and not camera_gnss_update:
        if "mtkgpio.inf" not in seen:
            raise ValueError("USB power control requires MtkGpio 0.1.7.2 or later")
        if "mtkusb.inf" not in seen:
            raise ValueError("MtkUsb is missing")
        if "mtkbattery.inf" not in seen:
            raise ValueError("Type-C power requires MtkBattery with the BAT0 charger interface")
    if any(pmic_versions.get(name, ()) >= minimum
           for name, minimum in PMIC_CLIENT_VERSIONS.items()):
        if pmic_versions.get("mtkspm.inf", ()) < PMIC_PROVIDER_VERSION:
            raise ValueError("PMIC clients require MtkSpm 0.1.2.13 or later")
    sensors_version = pmic_versions.get("mtksensors.inf", ())
    if sensors_version >= (0, 2, 4, 14):
        if sensors_version >= (0, 2, 4, 16):
            required_spm = (0, 1, 2, 23)
        elif sensors_version >= (0, 2, 4, 15):
            required_spm = (0, 1, 2, 22)
        else:
            required_spm = (0, 1, 2, 21)
        if pmic_versions.get("mtkspm.inf", ()) < required_spm:
            version = ".".join(map(str, required_spm))
            raise ValueError(f"MtkSensors SCP awake transport requires MtkSpm {version} or later")
    # GPU0 takes one driver: maliwddm, or the display-only MtkDisplay.
    if len(gpu_drivers) > 1 or not {"maliwddm.inf", "mtkdisplay.inf"}.issuperset(gpu_drivers):
        raise ValueError("Conflicting display providers: " + ", ".join(gpu_drivers))
    if "maliwddm.inf" in seen:
        if "mtkvcu.inf" not in seen:
            raise ValueError("maliwddm and mtkvcu are one build; ship both")
        if "mtkspm.inf" not in seen and not graphics_only:
            raise ValueError("GPU package requires MtkSpm")
    if "mtkconn.inf" in seen and "mtkwlan.inf" not in seen:
        # WLAN interface 3: the ISR masks WPDMA_INT_MSK and only MtkWlan re-arms it.
        raise ValueError("MtkConn and MtkWlan share WLAN interface 3; ship MtkWlan with MtkConn")
    if "mtkwlan.inf" in seen:
        if "mtkconn.inf" not in seen:
            raise ValueError("WLAN package requires MtkConn")
        wlan_bins = {"wifi_ram_code_soc2_2_1d_1.bin", "wifi_ram_code_soc2_2_1e_1.bin"}
        if not wlan_bins.issubset(seen):
            raise ValueError(
                "WLAN package requires both WIFI_RAM_CODE_soc2_2_1d_1.bin and WIFI_RAM_CODE_soc2_2_1e_1.bin"
            )
    # The modem parent publishes two children starting with the split
    # driver. Never install a parent alone or mix executor interface versions.
    if "mtkmdmnet.inf" in seen or pmic_versions.get("mtkmdm.inf", ()) >= (0, 1, 5, 39):
        parent_ids, parent_ver = modem_bindings.get("mtkmdm.inf", ([], ()))
        net_ids, net_ver = modem_bindings.get("mtkmdmnet.inf", ([], ()))
        if (pmic_versions.get("mtkmdm.inf", ()) < (0, 1, 5, 39)
                or parent_ids != [r"ACPI\HANA67B8"] or net_ids != [r"MTKMDM\EXEC0", r"MTKMDM\EXEC1"]
                or not parent_ver or net_ver != parent_ver
                or any(f"{stem}.sys" not in seen or seen[f"{stem}.sys"].parent != seen[f"{stem}.inf"].parent
                       for stem in ("mtkmdm", "mtkmdmnet"))):
            raise ValueError("Split modem requires matching MtkMdm and MtkMdmNet with both executors")
    if "mtkmdm.inf" in seen and "mtkspm.inf" not in seen:
        raise ValueError("Modem package requires MtkSpm")
    if pmic_versions.get("mtkmdm.inf", ()) >= (0, 1, 5, 24):
        if pmic_versions.get("mtkspm.inf", ()) < (0, 1, 2, 15):
            raise ValueError("Modem boot rail setup requires MtkSpm 0.1.2.15 or later")
    if any({"HANA67AF", "HANA67B1"} & ids for ids, _ in camera_bindings.values()):
        for name, (required_ids, minimum) in AUX_CAMERA_BINDINGS.items():
            ids, version = camera_bindings.get(name, (set(), ()))
            if ids != required_ids or version < minimum:
                raise ValueError(f"Aux camera ACPI requires matching {name} "
                                 f"{'.'.join(map(str, minimum))} or later")
    rows = []
    for p in sorted(files):
        if p.is_symlink() or not p.is_file():
            raise ValueError(f"Not a regular input file: {p.name}")
        rows.append(hashlib.sha256(p.read_bytes()).hexdigest() + "  " + p.relative_to(root).as_posix())
    return ("\r\n".join(rows) + "\r\n").encode("ascii"), count


def write_update_files(root, name, *details):
    """Add the standalone installer to a signed driver payload."""
    templates = Path(__file__).resolve().parent / "WoaUpdate"
    for file in TEMPLATE:
        shutil.copyfile(templates / file, root / file)
    write_set(root, name, *details)
    data, count = build_index(root)
    (root / "Files.sha256").write_bytes(data)
    return data, count


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()
    data, count = build_index(args.folder)
    index = args.folder / "Files.sha256"
    if args.check:
        if index.read_bytes() != data:
            parser.error("File index does not match the package")
    else:
        if index.is_symlink():
            parser.error("Refusing a linked index")
        index.write_bytes(data)
    print(f"{count} packages, {len(data.splitlines())} verified files")
