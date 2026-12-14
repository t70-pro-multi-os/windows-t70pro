#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check decode-gnss-diag.py against the record the emulated driver wrote.

Usage: DiagDecodeTest.py DECODER CAPTURE_HEX

CAPTURE_HEX is MtkGnssDiagCapture from the ARM64 test run: the last Diag
value DriverTest.c's DecoderSample left (L5 enabled, the engine running
L1 after OPEN(6) timed out, one final fix, one time injection, then D0
exit).
"""
import json
import subprocess
import sys
import tempfile
from pathlib import Path

decoder, capture = Path(sys.argv[1]), sys.argv[2]
data = bytes.fromhex(capture)
assert len(data) == 488, len(data)


def run(*args, text_in=None):
    return subprocess.run([sys.executable, "-I", str(decoder), *args], input=text_in, text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT)


def decoded(*args):
    p = run(*args, "--json")
    assert p.returncode == 0, p.stdout
    return json.loads(p.stdout)


r = decoded(capture)
expect = {"Magic": 0x44534E47, "Version": 1, "Size": 488, "Stage": 9, "Status": 0, "Detail": 0,
          "Fixes": 1, "FinalFixes": 1, "InjectTime": 1, "InjectPosition": 0, "Starts": 1,
          "StartFailures": 0, "Stops": 1, "Sessions": 1, "EngineState": 1, "StartType": 0,
          "PoisonCount": 0, "ImageBytes": 4096, "NmeaAccepted": 6, "Functions": 0x44,
          "ChipId": 0x6789, "AdieId": 0x6635, "IcFwVersion": 0x8A10, "Generation": 1,
          "LowerState": 1, "MaxWrite": 1996, "MaxRead": 16384}
for k, v in expect.items():
    assert r[k] == v, (k, r[k], v)
# L5 enabled, host built for L5, L5 disabled, AGNSS platform, image,
# location enabled; L5 not in use, not ready, no session.
assert r["Flags"] & 0x3FFF == 0x1000 | 0x4 | 0x8 | 0x100 | 0x400 | 0x20, hex(r["Flags"])
assert r["Lower"]["OpenFailures"] == 1 and r["Lower"]["LastStatus"] == 0xC00000B5
assert ((r["Lower"]["LastIoctl"] >> 2) & 0xFFF) - 0xA00 == 1
assert r["Host"]["Size"] == 128 and r["Host"]["BootAttempts"] == 1 and r["Host"]["LastAbort"] == "mock"
# The engine ran L1 without an error of its own.
assert r["Host"]["NmeaSentences"] == 17 and r["Host"]["LastError"] == 0
# Host LastError (offset 368) is signed.
signed = bytearray(data)
signed[368:372] = (-6).to_bytes(4, "little", signed=True)
assert decoded(signed.hex())["Host"]["LastError"] == -6

# The same record from a "reg query" dump with the DWORDs, a .reg export, a
# decimal byte list and a UTF-16 file.
with tempfile.TemporaryDirectory() as folder:
    folder = Path(folder)
    query = folder / "query.txt"
    query.write_text("\nHKEY_LOCAL_MACHINE\\SYSTEM\\CurrentControlSet\\Enum\\MTK\\MT6789_GNSS\\1&2\\"
                     "Device Parameters\\MtkGnss\n    Attempt    REG_DWORD    0x104\n"
                     "    Stage    REG_DWORD    0x9\n    Diag    REG_BINARY    " + capture.upper() +
                     "\n    PoisonCount    REG_DWORD    0x0\n")
    assert decoded(str(query)) == r
    p = run(str(query))
    assert p.returncode == 0 and "stage D0 exit" in p.stdout and "never returned" in p.stdout, p.stdout
    assert "Attempt 0x104 (attempt engine create)" in p.stdout, p.stdout
    lines = ",\\\n  ".join(",".join(f"{b:02x}" for b in data[i:i + 24]) for i in range(0, len(data), 24))
    export = folder / "export.reg"
    export.write_bytes(("Windows Registry Editor Version 5.00\r\n\r\n[HKEY_LOCAL_MACHINE\\x]\r\n"
                        "\"Stage\"=dword:00000009\r\n\"Diag\"=hex:" + lines.replace("\n", "\r\n") +
                        "\r\n").encode("utf-16"))
    assert decoded(str(export)) == r
    numbers = folder / "numbers.txt"
    numbers.write_text("\n".join(str(b) for b in data) + "\n")
    assert decoded(str(numbers)) == r
    # DWORDs without the binary value still report, and fail.
    only = folder / "only.txt"
    only.write_text("    Attempt    REG_DWORD    0x103\n    Stage    REG_DWORD    0x2\n")
    p = run(str(only))
    assert p.returncode == 1 and "Attempt 0x103" in p.stdout and "no Diag value" in p.stdout, p.stdout
assert run("-", text_in=capture).returncode == 0
report = run(capture).stdout
for text in ("L5 disabled after a failed open", "L5 enabled for this device", "functions 0x44 [GPS, GPS_L5]", "DSP boots 1",
             "last failure 0xc00000b5 IO_TIMEOUT on OPEN"):
    assert text in report, (text, report)

# Not a record.
for bad in (capture[:-2], "00" * 488, capture[:16] + "02" + capture[18:]):
    p = run(bad)
    assert p.returncode != 0, bad[:24]
assert run("abc").returncode != 0
print("decode-gnss-diag.py: emulated record, reg query, .reg, decimal and malformed inputs checked")
