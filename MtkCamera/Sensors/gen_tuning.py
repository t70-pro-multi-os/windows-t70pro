#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Colour constants of the sensor descriptors from the stock 3A tuning.

Usage: gen_tuning.py TUNING_DIR [--check SENSOR_SOURCE_DIR]

TUNING_DIR holds the stock vendor lib64/tuning/<name>_mipi_raw_tuning.so
(or .so.xz). For every sensor the descriptors use, prints the D65 colour
correction matrix (CCM4 of entry 1 of <name>mipiraw_CCM_0000) in Q10 and
the D65 white balance gain (words 21 and 23 of <name>mipiraw_AWB_0000) in
Q8. The stock tables count 512 as 1.0.

With --check, the CCM_* macros and the gain pair of every descriptor in
the sensor sources must equal these values. The original CameraSensor.c
argument also locates its adjacent Sensors directory.
"""

import lzma
import re
import struct
import sys
from pathlib import Path

# Descriptor name, tuning library prefix, CCM macro in the sensor sources.
SENSORS = (
    ("ov13b10", "ov13b10main", "CCM_SHARED"),
    ("ov13855", "ov13855", "CCM_SHARED"),
    ("ov8856", "ov8856", "CCM_SHARED"),
    ("ov08d10", "ov08d10", "CCM_OV08D10"),
    ("gc030a", "gc030a", "CCM_SHARED"),
)
CCM_ENTRY_WORDS = 94   # 4 header words, 5 matrices of 6 words, gains
CCM_ENTRY = 1
CCM_D65 = 4
AWB_D65_R, AWB_D65_B = 21, 23
AWB_WORDS = 24


class Elf:
    """Symbols and file-backed loadable bytes of an ELF64 little-endian image."""

    def __init__(self, data):
        if data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
            raise ValueError("not an ELF64 little-endian image")
        self.data = data
        phoff, shoff = struct.unpack_from("<QQ", data, 0x20)
        phentsize, phnum, shentsize, shnum = struct.unpack_from("<HHHH", data, 0x36)
        self.loads = []
        for i in range(phnum):
            ptype, _, off, va, _, filesz, _, _ = struct.unpack_from("<IIQQQQQQ", data, phoff + i * phentsize)
            if ptype == 1:
                self.loads.append((va, off, filesz))
        sections = [struct.unpack_from("<IIQQQQIIQQ", data, shoff + i * shentsize) for i in range(shnum)]
        self.symbols = {}
        for _, stype, _, _, off, size, link, _, _, _ in sections:
            if stype not in (2, 11):
                continue
            strings = sections[link][4]
            for j in range(size // 24):
                name, _, _, _, value, length = struct.unpack_from("<IBBHQQ", data, off + j * 24)
                end = data.index(b"\0", strings + name)
                text = data[strings + name:end].decode("ascii", "replace")
                if value and text:
                    self.symbols.setdefault(text, (value, length))

    def read(self, va, size):
        for base, off, filesz in self.loads:
            if base <= va and va + size <= base + filesz:
                return self.data[off + va - base:off + va - base + size]
        raise ValueError("%#x+%#x is not file-backed" % (va, size))

    def words(self, symbol, first, count, fmt):
        va, size = self.symbols[symbol]
        if (first + count) * 4 > size:
            raise ValueError("%s is %d bytes" % (symbol, size))
        return struct.unpack("<%d%s" % (count, fmt), self.read(va + first * 4, count * 4))


def s13(value):
    value &= 0x1FFF
    return value - 0x2000 if value & 0x1000 else value


def half_up(value):
    return (value + 1) // 2


def load(directory, prefix):
    for name in (prefix + "_mipi_raw_tuning.so", prefix + "_mipi_raw_tuning.so.xz"):
        path = directory / name
        if path.is_file():
            data = path.read_bytes()
            return Elf(lzma.decompress(data) if name.endswith(".xz") else data)
    raise SystemExit("%s: no %s_mipi_raw_tuning.so[.xz]" % (directory, prefix))


def tuning(elf, prefix):
    words = elf.words(prefix + "mipiraw_CCM_0000", CCM_ENTRY * CCM_ENTRY_WORDS + 4 + CCM_D65 * 6, 6, "I")
    ccm = []
    for row in range(3):
        packed, third = words[2 * row], words[2 * row + 1]
        ccm += [s13(packed), s13(packed >> 16), s13(third)]
    for row in range(3):
        if sum(ccm[3 * row:3 * row + 3]) != 512:
            raise SystemExit("%s: CCM row %d does not sum to 512" % (prefix, row))
    awb = elf.words(prefix + "mipiraw_AWB_0000", 0, AWB_WORDS, "i")
    if awb[AWB_D65_R + 1] != 512:
        raise SystemExit("%s: D65 green gain is not 512" % prefix)
    return [2 * c for c in ccm], half_up(awb[AWB_D65_R]), half_up(awb[AWB_D65_B])


def check(source, values):
    directory = source if source.is_dir() else source.with_name("Sensors")
    shared = directory / "SensorModel.h"
    split_sources = shared.is_file()
    common = shared.read_text() if split_sources else source.read_text()
    errors = 0
    for name, (ccm, red, blue) in values.items():
        text = (directory / f"{name}.c").read_text() if split_sources else common
        macro = SENSORS_BY_NAME[name][2]
        found = re.search(r"#define %s \{([^}]*)\}" % macro, common if macro == "CCM_SHARED" else text)
        listed = [int(v) for v in found.group(1).split(",")] if found else None
        if listed != ccm:
            print("%s: %s is %s, stock %s" % (name, macro, listed, ccm))
            errors += 1
        entry = re.search(r'\{"%s",.*?%s, (\d+)u, (\d+)u, MTK_SENSOR_CSI_RAW10\}' % (name, macro), text, re.S)
        gains = (int(entry.group(1)), int(entry.group(2))) if entry else None
        if gains != (red, blue):
            print("%s: D65 gain is %s, stock %s" % (name, gains, (red, blue)))
            errors += 1
    return errors


SENSORS_BY_NAME = {s[0]: s for s in SENSORS}


def main(argv):
    if len(argv) not in (2, 4) or (len(argv) == 4 and argv[2] != "--check"):
        raise SystemExit(__doc__)
    directory = Path(argv[1])
    values = {}
    for name, prefix, macro in SENSORS:
        values[name] = tuning(load(directory, prefix), prefix)
        ccm, red, blue = values[name]
        print("%-8s %-11s {%s} R %d B %d" % (name, macro, ", ".join(map(str, ccm)), red, blue))
    if len(argv) == 4:
        errors = check(Path(argv[3]), values)
        print("Camera sensor sources %s the stock tuning" % ("match" if not errors else "differ from"))
        return 1 if errors else 0
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
