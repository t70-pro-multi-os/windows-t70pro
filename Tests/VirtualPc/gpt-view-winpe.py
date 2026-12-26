#!/usr/bin/env python3
"""Test only: what WinPE does with the GPT view of MtkUfs (Windows/MtkUfs/GptView.h).

A separate NVMe disk contains the 61 smaller Android LU2 partitions in
their V1.08 order, one Windows FAT partition and free space. Apply the
GPT attributes presented by MtkUfs. WinPE must keep nvram and super on a
normal delete request and create one new partition in the free space.
Trace both table writes, run GptViewTests --restore and check both CRCs and
every original entry byte for byte.

This measures Windows partition handling only. DriverTest exercises the
miniport, which refuses writes to the entire Android disk, including the
free space. --plain omits the view and deletes and reports the Windows
layout before any header repairs.

  python3 gpt-view-winpe.py --winpe BASE/winpe.img --work <new folder>
The base of the temporary boot disk is the one make-base.py makes. Alternatively, use
--sign-dir <signing work folder> for the older standalone WinPE environment.
The signing folder provides inputs/ (Windows/Tools/signing/README.md).
"""
import argparse
import json
import runpy
import shutil
import struct
import subprocess
import sys
import zlib
from pathlib import Path

from android_gpt import STOCK

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[2]
BASIC = "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7"
SIZE = 12 * 1024**3
SIZES = {"super": "512MiB", "userdata": "1GiB"}
NUM = {n: i + 1 for i, n in enumerate(STOCK)}  # diskpart numbers partitions in table order

ap = argparse.ArgumentParser()
boot = ap.add_mutually_exclusive_group(required=True)
boot.add_argument("--winpe", type=Path, help="winpe.img from make-base.py, used as a read-only base")
boot.add_argument("--sign-dir", type=Path)
ap.add_argument("--work", required=True, type=Path)
ap.add_argument("--plain", action="store_true", help="no view: the disk as Windows sees it without MtkUfs")
ap.add_argument("--trace", action="store_true", help="log every write QEMU makes and list the ones to this disk's GPT areas")
args = ap.parse_args()
W = args.work.resolve()
W.mkdir(parents=True, exist_ok=False)
if args.winpe:
    if not args.winpe.is_file():
        ap.error("--winpe must be a file")
    # WinPE writes to the boot disk. Keep these writes on an overlay.
    subprocess.run(["qemu-img", "create", "-q", "-f", "qcow2", "-F", "raw",
                    "-b", str(args.winpe.resolve()), str(W / "boot.qcow2")], check=True)

    def run(*command):
        return subprocess.check_output(command, stderr=subprocess.PIPE)
else:
    P = runpy.run_path(str(args.sign_dir / "prepare-sign.py"))
    run = P["run"]


def gpt(path):
    """Both GPT copies of a 512-byte-sector image: validity and entries by unique GUID."""
    with open(path, "rb") as f:
        def read(lba, n):
            f.seek(lba * 512)
            return f.read(n * 512)
        out = {}
        hdr = read(1, 1)
        for name, lba in (("primary", 1), ("backup", struct.unpack_from("<Q", hdr, 32)[0])):
            h = bytearray(read(lba, 1)[:92])
            crc = struct.unpack_from("<I", h, 16)[0]
            h[16:20] = b"\0" * 4
            entries_lba, count, size, array_crc = struct.unpack_from("<QIII", h, 72)
            array = read(entries_lba, (count * size + 511) // 512)[:count * size]
            entries = {}
            for i in range(count):
                e = array[i * size:(i + 1) * size]
                if any(e[:16]):
                    entries[e[16:32].hex()] = e
            out[name] = dict(header_ok=zlib.crc32(h) == crc, array_ok=zlib.crc32(array) == array_crc,
                             entries=entries, array_crc=array_crc)
        return out


def attr(e):
    return struct.unpack_from("<Q", e, 48)[0]


def name(e):
    return e[56:128].decode("utf-16-le").split("\0")[0]


# 1. The disk, and the GptView tool.
tool = W / "GptViewTests"
subprocess.run(["gcc", "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror",
                str(REPO / "Windows/MtkUfs/GptView.c"), str(REPO / "Windows/MtkUfs/GptViewTests.c"),
                "-o", str(tool)], check=True)
print(subprocess.check_output([str(tool)], text=True).strip())
parts = W / "parts.img"
with parts.open("xb") as f:
    f.truncate(SIZE)
layout = "label: gpt\n" + "".join(f"size={SIZES.get(n, '8MiB')}, type={BASIC}, name={n}\n" for n in STOCK)
layout += f"size=64MiB, type={BASIC}, name=\"Basic data partition\"\n"
subprocess.run(["/usr/sbin/sfdisk", "-q", str(parts)], input=layout, text=True, check=True)
table = json.loads(subprocess.check_output(["/usr/sbin/sfdisk", "-J", str(parts)]))["partitiontable"]["partitions"]
fat = [p for p in table if p.get("name") == "Basic data partition"][0]
subprocess.run(["mkfs.fat", "-F", "16", "-n", "WINDATA", "--offset", str(fat["start"]), str(parts),
                str(fat["size"] // 2)], check=True, stdout=subprocess.DEVNULL)
truth = gpt(parts)
assert all(c["header_ok"] and c["array_ok"] for c in truth.values())
if not args.plain:
    print(subprocess.check_output([str(tool), "--show", str(parts), "512"], text=True).strip())
view = gpt(parts)
assert all(c["header_ok"] and c["array_ok"] for c in view.values()), "view broke a CRC"
assert view["primary"]["array_crc"] == truth["primary"]["array_crc"]
hidden = sum(1 for e in view["primary"]["entries"].values() if attr(e) >> 62 == 3)
required = sorted(name(e) for e in view["primary"]["entries"].values() if attr(e) & 1)
print(f"view: {hidden} entries hidden, {len(required)} platform required, CRCs unchanged;",
      "not required:", sorted(set(STOCK) - set(required)))

# 2. WinPE: list volumes, create a partition in the free space, list again.
if not args.plain:
    assert required == sorted(STOCK) and hidden == len(STOCK)
probe_cmd = r"""
@echo off
setlocal EnableExtensions EnableDelayedExpansion
set "out=%~d0\Result"
mkdir "%out%" 2>nul
mountvol > "%out%\mountvol-before.txt"
(echo list disk) > "%out%\list.txt"
(echo list volume) >> "%out%\list.txt"
diskpart /s "%out%\list.txt" > "%out%\list-before.txt" 2>&1
set "disk="
for /f "tokens=2" %%a in ('type "%out%\list-before.txt" ^| find " 12 GB "') do set "disk=%%a"
if not defined disk (
    echo NO_DISK > "%out%\completion.txt"
    exit /b 0
)
(
echo select disk !disk!
echo detail disk
%PROBE%
echo create partition primary size=200
echo detail partition
echo list partition
) > "%out%\probe.txt"
diskpart /s "%out%\probe.txt" > "%out%\probe-out.txt" 2>&1
mountvol > "%out%\mountvol-after.txt"
diskpart /s "%out%\list.txt" > "%out%\list-after.txt" 2>&1
echo COMPLETE > "%out%\completion.txt"
exit /b 0
""".replace("%PROBE%", "rem plain: no deletes" if args.plain else "\n".join([
    f"echo select partition {NUM['nvram']}", "echo detail partition", "echo delete partition noerr",
    f"echo select partition {NUM['super']}", "echo detail partition", "echo delete partition noerr"]))
if args.winpe:
    # Only this service command and its output go to the exchange disk.
    t70vm = runpy.run_path(str(HERE / "t70vm.py"))
    t70vm["write_fat32"](W / "transfer.img", 320 * 1024**2, "T70X",
                         {"t70/pe.cmd": probe_cmd.strip().replace("\n", "\r\n").encode("ascii") + b"\r\n"},
                         partition=1048576)
    transfer = str(W / "transfer.img") + "@@1048576"
else:
    batch = P["batch"]
    batch(W / "WOASERV.TAG", "WOA GPT view probe")
    batch(W / "service.cmd", probe_cmd)
    transfer = P["fat_disk"](W / "transfer.img", 256 * 1024**2, "WOASERV")
    run("mcopy", "-i", transfer, str(W / "WOASERV.TAG"), str(W / "service.cmd"), "::/")
    wim = W / "probe.wim"
    shutil.copyfile(args.sign_dir / "inputs/original.wim", wim)
    batch(W / "winpeshl.ini", "[LaunchApps]\nX:\\Windows\\System32\\cmd.exe, /c X:\\Windows\\System32\\WoaServiceStart.cmd")
    batch(W / "WoaServiceStart.cmd", P["START"])
    for fn in ("winpeshl.ini", "WoaServiceStart.cmd"):
        P["wim_update"](wim, 2, f'add "{W / fn}" "/Windows/System32/{fn}"')
    P["make_control_disk"](W / "boot.img", wim, args.sign_dir / "inputs/original.bcd", "WOABOOT")
    wim.unlink()
fw = Path("/usr/share/AAVMF")
shutil.copyfile(fw / "AAVMF_VARS.fd", W / "vars.fd")
drives = []
for disk, serial in (("boot", "WOABOOT"), ("transfer", "WOATRANSFER"), ("parts", "WOAPARTS")):
    start = disk == "boot" and args.winpe is not None
    image, fmt = (W / "boot.qcow2", "qcow2") if start else (W / (disk + ".img"), "raw")
    drives += ["-drive", f"if=none,format={fmt},id={disk},file={image}",
               "-device", f"nvme,drive={disk},serial={serial}" + (",bootindex=1" if disk == "boot" else "")]
cmd = ["qemu-system-aarch64", "-M", "virt,gic-version=3,acpi=on", "-accel", "tcg,thread=multi", "-cpu", "cortex-a76",
       "-m", "4096", "-smp", "4", "-nodefaults", "-nic", "none", "-display", "none", "-device", "ramfb",
       "-drive", f"if=pflash,unit=0,format=raw,readonly=on,file={fw}/AAVMF_CODE.no-secboot.fd",
       "-drive", f"if=pflash,unit=1,format=raw,file={W / 'vars.fd'}", *drives,
       "-serial", f"file:{W / 'serial.log'}", "-no-reboot"]
if args.trace:
    cmd += ["-d", "trace:blk_co_pwritev", "-D", str(W / "trace.log")]
print("WinPE running", flush=True)
with (W / "qemu.log").open("w") as log:
    subprocess.run(cmd, stdout=log, stderr=log, timeout=2400, check=True)
res = W / "Result"
res.mkdir()
for fn in ("completion.txt", "mountvol-before.txt", "mountvol-after.txt", "list-before.txt", "list-after.txt",
           "probe-out.txt"):
    try:
        (res / fn).write_bytes(run("mtype", "-i", transfer, "::/Result/" + fn))
    except subprocess.CalledProcessError:
        pass
if (res / "completion.txt").read_text(errors="replace").strip() != "COMPLETE":
    sys.exit("WinPE did not finish the partition checks")
probe = (res / "probe-out.txt").read_text(encoding="utf-8", errors="replace").replace("\r", "")
for line in probe.splitlines():
    if any(k in line for k in ("Partition ", "Required", "Hidden", "Attrib", "delete", "protected", "success", "rror")):
        print("  diskpart:", line.strip())

# 3. What Windows wrote, and what MtkUfs would have stored.
if args.trace:
    import re
    writes = [(m[1], int(m[2]), int(m[3])) for m in re.finditer(r"blk_co_pwritev blk (\S+) bs \S+ offset (\d+) bytes (\d+)",
                                                             (W / "trace.log").read_text(errors="replace"))]
    mine = {b for b, off, n in writes if off + n == SIZE}  # the backup header is the last sector
    gpt_writes = [(off // 512, n // 512) for b, off, n in writes
                  if b in mine and (off < 2048 * 512 or off + n > SIZE - 64 * 512)]
    shapes = sorted(set(gpt_writes))
    print(f"GPT writes: {len(gpt_writes)}, shapes {shapes}")
    last = SIZE // 512 - 1
    if not gpt_writes or not all((lba == 1 and n >= 33) or (lba + n - 1 == last and n >= 33)
                                 for lba, n in gpt_writes):
        sys.exit("Missing or incomplete GPT writes in the trace")
with parts.open("rb") as f:
    area = f.read(2048 * 512)
    used = [lba for lba in range(2048) if any(area[lba * 512:(lba + 1) * 512])]
    print(f"primary area: header says entries at {struct.unpack_from('<Q', area, 512 + 72)[0]}, "
          f"blocks in use {used[:3]}..{used[-3:]} ({len(used)})")
after = gpt(parts)
print("written by Windows:", {k: (c["header_ok"], c["array_ok"], len(c["entries"])) for k, c in after.items()})
# Windows leaves the primary header pointing at FirstUsable - entry blocks
# while it writes the entries at LBA 2 (GptView.c FixPrimary), so the
# primary copy is invalid until MtkUfs fixes the header; read the backup.
written = after["backup"]["entries"]
new = [e for u, e in written.items() if u not in truth["backup"]["entries"]]
print("new entries:", [(name(e), hex(attr(e))) for e in new])
names_after = {name(e) for e in written.values()}
gone = sorted(set(STOCK) - names_after)
print("deleted by Windows:", gone)
kept = sum(1 for u, e in view["backup"]["entries"].items() if written.get(u) == e)
print(f"entries kept as shown: {kept} of {len(view['backup']['entries'])}")
if not args.plain:
    print(subprocess.check_output([str(tool), "--restore", str(parts), "512"], text=True).strip())
else:
    # The control run is the unmodified Windows layout. Require its working
    # backup and report whether Windows also wrote a usable primary table.
    if not after["backup"]["array_ok"] or not after["backup"]["header_ok"]:
        sys.exit("Unusable backup GPT in the control run")
    sys.exit(0 if len(new) == 1 and not gone and kept == len(truth["backup"]["entries"]) else 1)
final = gpt(parts)
ok = all(c["header_ok"] and c["array_ok"] for c in final.values())
same = all(final[k]["entries"].get(u) == e for k in ("primary", "backup") for u, e in truth[k]["entries"].items()
           if name(e) not in gone)
print(f"stored after restore: CRCs valid {ok}, remaining original entries byte for byte {same}")

firmware = {u: e for u, e in truth["backup"]["entries"].items() if name(e) in STOCK}
kept_fw = all(u in written and written[u][32:48] == e[32:48] and written[u][:16] == e[:16] for u, e in firmware.items())
print("result:", "nvram kept" if "nvram" not in gone else "NVRAM DELETED",
      "| super deleted" if "super" in gone else "| super kept",
      f"| all {len(firmware)} original Android entries kept: {kept_fw}")
sys.exit(0 if ok and same and len(new) == 1 and not gone and kept_fw else 1)
