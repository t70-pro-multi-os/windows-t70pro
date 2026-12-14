#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Decode the deep idle record of MtkCpu.

Input is either a `reg export` of the MtkCpu Parameters key

    reg export HKLM\\SYSTEM\\CurrentControlSet\\Services\\MtkCpu\\Parameters idle.reg

or a raw 4 KiB record page (MtkIdleRecord.h). The export holds the guard
values, the flags of the last boot, DeepIdleSession (copy of the page taken
every 10 minutes and at clean shutdown) and DeepIdlePrevious (the page as the
firmware kept it from the boot before, read at the next boot: CPUs still
"inside" a state there are where that boot stopped).
"""
import argparse
import json
import re
import struct
import sys
from pathlib import Path

PAGE_SIZE = 0x1000
TIMER_OFFSET, BOOT_OFFSET, SESSION_OFFSET = 0x000, 0x100, 0x200
BOOT_MAGIC = 0x544F4F42454C4449       # "IDLEBOOT"
SESSION_MAGIC = 0x4E4F495353454C44    # "DLESSION"
DIAG_MAGIC = 0x47444953               # "SIDG"
STATES = ("wfi", "cpuoff", "clusteroff", "mcusysoff")
CPUS = 8
GUARD_NAMES = ("DeepIdlePolicy", "DeepIdleCap", "DeepIdleConfirmed", "DeepIdleRunning",
               "DeepIdleStrikes", "DeepIdleFallbacks", "DeepIdleLastFailure", "DeepIdleBoots")
FLAGS = {0x01: "fallback", 0x02: "no-timer", 0x04: "arm-failed", 0x08: "shutdown", 0x10: "previous"}
COUNTER_FORMAT = "<6IQ"          # MTK_IDLE_STATE_COUNTERS
CPU_FORMAT = "<IIQQ"              # MTK_IDLE_CPU_RECORD header
SESSION_FORMAT = "<QQIIIIQQII"    # MTK_IDLE_SESSION header
DIAG_FORMAT = "<12I7Q"            # SYST_DIAG
BOOT_FORMAT = "<QQQQII"           # MTK_IDLE_BOOT_HEADER


def flag_names(flags):
    names = [name for bit, name in FLAGS.items() if flags & bit]
    unknown = flags & ~sum(FLAGS)
    return names + ([hex(unknown)] if unknown else [])


def ntstatus(value):
    return "0x%08X" % (value & 0xFFFFFFFF)


def decode_page(page):
    if len(page) != PAGE_SIZE:
        raise ValueError("record page must be %d bytes, got %d" % (PAGE_SIZE, len(page)))
    result = {}
    magic, seq, inverse, previous, version, retained = struct.unpack_from(BOOT_FORMAT, page, BOOT_OFFSET)
    result["boot"] = {"valid": magic == BOOT_MAGIC and version == 1 and seq != 0 and
                      inverse == (~seq & 0xFFFFFFFFFFFFFFFF),
                      "sequence": seq, "previous_sequence": previous, "retained": retained}

    diag = struct.unpack_from(DIAG_FORMAT, page, TIMER_OFFSET)
    if diag[0] == DIAG_MAGIC:
        names = ("magic", "version", "size", "kind", "register_status", "initialize_count",
                 "arm_count", "ack_count", "stop_count", "arm_reject_count", "clamp_count",
                 "reserved", "last_arm_ticks", "max_arm_ticks", "last_arm_counter",
                 "last_ack_counter", "max_late_ticks", "sequence", "boot_sequence")
        timer = dict(zip(names, diag))
        timer["register_status"] = ntstatus(timer["register_status"])
        for key in ("magic", "reserved", "size", "version"):
            timer.pop(key)
        timer["kind"] = {1: "mediatek-syst", 2: "arm-phys"}.get(timer["kind"], timer["kind"])
        result["timer"] = timer
    else:
        result["timer"] = None

    header = struct.unpack_from(SESSION_FORMAT, page, SESSION_OFFSET)
    (smagic, sseq, sversion, ssize, level, armed, frequency, armed_counter, flags, _) = header
    if smagic != SESSION_MAGIC or sversion != 1:
        result["session"] = None
        return result
    session = {"sequence": sseq, "level": level, "level_name": STATES[level] if level < 4 else level,
               "armed": armed, "counter_hz": frequency, "armed_counter": armed_counter,
               "flags": flag_names(flags), "cpus": []}
    offset = SESSION_OFFSET + struct.calcsize(SESSION_FORMAT)
    cpu_size = struct.calcsize(CPU_FORMAT) + 4 * struct.calcsize(COUNTER_FORMAT)
    if ssize != struct.calcsize(SESSION_FORMAT) + CPUS * cpu_size:
        raise ValueError("session size %d does not match this decoder" % ssize)
    for cpu in range(CPUS):
        base = offset + cpu * cpu_size
        current, last, enter, leave = struct.unpack_from(CPU_FORMAT, page, base)
        states = {}
        for index, name in enumerate(STATES):
            entries, resumed, returned, failed, short, _, ticks = struct.unpack_from(
                COUNTER_FORMAT, page, base + struct.calcsize(CPU_FORMAT) + index * struct.calcsize(COUNTER_FORMAT))
            states[name] = {"entries": entries, "resumed": resumed, "returned": returned,
                            "failed": failed, "short": short, "ticks": ticks,
                            "residency_ms": round(ticks * 1000 / frequency, 3) if frequency else None}
        session["cpus"].append({"cpu": cpu, "inside": STATES[current - 1] if 0 < current <= 4 else None,
                                "last": STATES[last] if last < 4 else last,
                                "enter_counter": enter, "exit_counter": leave, "states": states})
    # Where a boot that ended without a clean shutdown stopped.
    session["inside_at_end"] = [{"cpu": c["cpu"], "state": c["inside"], "enter_counter": c["enter_counter"]}
                                for c in session["cpus"] if c["inside"]]
    result["session"] = session
    return result


def parse_reg(text):
    """Values of the first key of a `reg export` file: dword and hex only."""
    values = {}
    joined = re.sub(r"\\\r?\n\s*", "", text)
    for line in joined.splitlines():
        match = re.match(r'^"([^"]+)"=(dword|hex(?:\(([0-9a-fA-F]+)\))?):(.*)$', line.strip())
        if not match:
            continue
        name, kind, subtype, data = match.groups()
        if kind == "dword":
            values[name] = int(data, 16)
        else:
            raw = bytes(int(b, 16) for b in data.split(",") if b.strip())
            values[name] = int.from_bytes(raw[:4], "little") if subtype == "4" else raw
    return values


def read_input(path):
    data = Path(path).read_bytes()
    if len(data) == PAGE_SIZE and not data.startswith((b"\xff\xfe", b"Windows Registry")):
        return {"page": decode_page(data)}
    text = data.decode("utf-16") if data.startswith(b"\xff\xfe") else data.decode("utf-8", "replace")
    values = parse_reg(text)
    out = {"guard": {name: values.get(name) for name in GUARD_NAMES}}
    for name in ("DeepIdleBootFlags", "DeepIdleBootLevel", "DeepIdleRecordStatus"):
        if name in values:
            out[name] = values[name]
    if "DeepIdleBootFlags" in out:
        out["DeepIdleBootFlags"] = flag_names(out["DeepIdleBootFlags"])
    if "DeepIdleRecordStatus" in out:
        out["DeepIdleRecordStatus"] = ntstatus(out["DeepIdleRecordStatus"])
    for name in ("DeepIdleSession", "DeepIdlePrevious"):
        if isinstance(values.get(name), bytes):
            out[name] = decode_page(values[name])
    return out


def print_session(title, page, out):
    session = page["session"]
    boot = page["boot"]
    print("%s: boot %d (previous %d, retained %d)" % (title, boot["sequence"], boot["previous_sequence"],
                                                     boot["retained"]), file=out)
    if page["timer"]:
        t = page["timer"]
        print("  always-on timer %s: register %s, init %d, arm %d, ack %d, stop %d, rejected %d, "
              "max late %d ticks" % (t["kind"], t["register_status"], t["initialize_count"], t["arm_count"],
                                     t["ack_count"], t["stop_count"], t["arm_reject_count"], t["max_late_ticks"]),
              file=out)
    else:
        print("  always-on timer: no status (extension not loaded in that boot)", file=out)
    if not session:
        print("  no idle session", file=out)
        return
    print("  session of boot %d: level %s, armed %d, flags %s" % (
        session["sequence"], session["level_name"], session["armed"], ",".join(session["flags"]) or "-"), file=out)
    for cpu in session["cpus"]:
        parts = []
        for name, s in cpu["states"].items():
            if s["entries"]:
                parts.append("%s %d (resumed %d, returned %d, failed %d, short %d) %.1f ms" % (
                    name, s["entries"], s["resumed"], s["returned"], s["failed"], s["short"],
                    s["residency_ms"] or 0))
        inside = " INSIDE %s" % cpu["inside"] if cpu["inside"] else ""
        print("  cpu%d%s: %s" % (cpu["cpu"], inside, "; ".join(parts) or "no entries"), file=out)
    if session["inside_at_end"]:
        print("  stopped inside: %s" % ", ".join("cpu%d %s" % (c["cpu"], c["state"])
                                                  for c in session["inside_at_end"]), file=out)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("input", help="reg export of MtkCpu\\Parameters or a raw 4 KiB page")
    parser.add_argument("--json", action="store_true", help="print the decoded record as JSON")
    args = parser.parse_args()
    data = read_input(args.input)
    if args.json:
        json.dump(data, sys.stdout, indent=1)
        print()
        return
    if "page" in data:
        print_session("page", data["page"], sys.stdout)
        return
    guard = data["guard"]
    print("guard: " + ", ".join("%s=%s" % (k[8:], v) for k, v in guard.items()))
    for name in ("DeepIdleBootLevel", "DeepIdleBootFlags", "DeepIdleRecordStatus"):
        if name in data:
            print("%s: %s" % (name, data[name]))
    for name, title in (("DeepIdlePrevious", "previous boot"), ("DeepIdleSession", "last snapshot")):
        if name in data:
            print_session(title, data[name], sys.stdout)


if __name__ == "__main__":
    main()
