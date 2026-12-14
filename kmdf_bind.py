#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check a linked KMDF driver's bind information the way the framework does.

FxDriverEntry (wdfdriverentry.lib) hands WdfBindInfo to WdfVersionBind before
the driver's own DriverEntry runs. Wdf01000.sys checks it in
WdfBindClientHelper; when that check fails it returns STATUS_INVALID_PARAMETER
and logs Wdf01000 event 1 (WDFVER_MINOR_VERSION_NOT_SUPPORTED) with the text
"Driver Version: <major>.<target> Kmdf Lib. Version: <major>.<minor>", the
binding fails, and Plug and Play reports STATUS_FAILED_DRIVER_ENTRY (Code 37)
without the driver's DriverEntry ever running. The check rejects:

  - a major version other than the library's;
  - a Size other than WDF_BIND_INFO (0x30) or WDF_BIND_INFO2 (0x58);
  - WDF_BIND_INFO: a target minor version above the library's;
  - WDF_BIND_INFO2: *MinimumVersionRequired above the target minor version or
    above the library's minor version;
  - WDF_BIND_INFO2 with a target below the library's: more functions or
    structures than the library has;
  - WDF_BIND_INFO2 with a target above the library's: fewer functions or
    structures than the library has.

wdffuncenum.h defines WdfMinimumVersionRequired as KMDF_MINIMUM_VERSION_REQUIRED,
else KMDF_VERSION_MINOR, else (ULONG)-1, so a driver compiled without
KMDF_VERSION_MINOR can never bind. The event text shows only the target
version, not the minimum that caused the rejection.

Usage: kmdf_bind.py IMAGE [--map MAP]   prints the bind information as JSON
and exits nonzero if a supported framework would reject it.
"""
import argparse
import json
import re
import struct
import sys
from pathlib import Path

BIND_INFO_V1 = 0x30
BIND_INFO_V2 = 0x58
COMPONENT = "KmdfLibrary"

# The KMDF 1.33 headers and stub library every driver here is built with.
TARGET = (1, 33)
TARGET_FUNCTIONS = 458
TARGET_STRUCTURES = 81

# Frameworks the drivers must bind to: (major, minor, functions, structures).
# 1.33 is the build target; 1.35 is Wdf01000.sys of current Windows 11 ARM64
# (its WdfLibraryInfo and the counts WdfBindClientHelper compares against).
FRAMEWORKS = ((1, 33, 458, 81), (1, 35, 458, 81))

MAP_SYMBOLS = ("WdfBindInfo", "WdfMinimumVersionRequired", "WdfClientVersionHigherThanFramework",
               "WdfFunctionCount", "WdfStructureCount", "WdfStructures")


class Image:
    """Virtual-address view of a PE32+ image: section data, zero fill past it."""

    def __init__(self, data):
        if data[:2] != b"MZ":
            raise ValueError("not a PE image")
        pe = struct.unpack_from("<I", data, 0x3C)[0]
        if data[pe:pe + 4] != b"PE\0\0":
            raise ValueError("not a PE image")
        count = struct.unpack_from("<H", data, pe + 6)[0]
        optional_size = struct.unpack_from("<H", data, pe + 20)[0]
        optional = pe + 24
        if struct.unpack_from("<H", data, optional)[0] != 0x20B:
            raise ValueError("not a PE32+ image")
        self.base = struct.unpack_from("<Q", data, optional + 24)[0]
        self.data = data
        self.sections = []
        for index in range(count):
            header = optional + optional_size + 40 * index
            virtual_size, rva, raw_size, raw = struct.unpack_from("<IIII", data, header + 8)
            self.sections.append((rva, max(virtual_size, raw_size), raw, raw_size))

    def read(self, address, length):
        rva = address - self.base
        for start, span, raw, raw_size in self.sections:
            if start <= rva and rva + length <= start + span:
                offset = rva - start
                stored = self.data[raw + offset:raw + min(raw_size, offset + length)] if offset < raw_size else b""
                return stored + bytes(length - len(stored))
        raise ValueError(f"address {address:#x} is outside the image")

    def u32(self, address):
        return struct.unpack("<I", self.read(address, 4))[0]

    def u64(self, address):
        return struct.unpack("<Q", self.read(address, 8))[0]

    def find_component(self):
        """Address of the one WDF_BIND_INFO whose Component is L"KmdfLibrary"."""
        text = (COMPONENT + "\0").encode("utf-16-le")
        found = []
        offset = self.data.find(text)
        while offset >= 0:
            pointer = struct.pack("<Q", self.address(offset))
            position = self.data.find(pointer)
            while position >= 0:
                found.append(position - 8)
                position = self.data.find(pointer, position + 1)
            offset = self.data.find(text, offset + 2)
        if len(found) != 1:
            raise ValueError(f"expected one KMDF bind info, found {len(found)}")
        return self.address(found[0])

    def address(self, offset):
        for rva, span, raw, raw_size in self.sections:
            if raw <= offset < raw + raw_size:
                return self.base + rva + offset - raw
        raise ValueError(f"file offset {offset:#x} is outside the image sections")


def map_symbols(text, names=MAP_SYMBOLS):
    """Absolute addresses of names in an lld-link or link.exe /map file."""
    found = {name: set() for name in names}
    for line in text.splitlines():
        fields = line.split()
        if (len(fields) >= 3 and re.fullmatch(r"[0-9A-Fa-f]{4}:[0-9A-Fa-f]{8}", fields[0])
                and fields[1] in found):
            found[fields[1]].add(int(fields[2], 16))
    result = {}
    for name, values in found.items():
        if len(values) != 1:
            raise ValueError(f"map symbol {name} must appear exactly once, found {len(values)}")
        result[name] = values.pop()
    return result


def read_bind_info(data, symbols=None):
    """Decode the image's WDF_BIND_INFO(2); with map symbols, check its cells."""
    image = Image(data)
    address = symbols["WdfBindInfo"] if symbols else image.find_component()
    size = image.u32(address)
    component = image.u64(address + 8)
    major, minor, build, functions = struct.unpack("<IIII", image.read(address + 0x10, 16))
    text = image.read(component, 2 * (len(COMPONENT) + 1)).decode("utf-16-le")
    info = {"address": address, "size": size, "component": text.rstrip("\0"),
            "major": major, "minor": minor, "build": build, "functions": functions}
    if size == BIND_INFO_V2:
        cells = struct.unpack("<5Q", image.read(address + 0x30, 40))
        minimum, higher, count, structures, table = cells
        info.update(minimum=image.u32(minimum), function_count_cell=image.u32(count),
                    structures=image.u32(structures), cells=cells)
        if symbols:
            expected = tuple(symbols[name] for name in MAP_SYMBOLS[1:])
            if cells != expected:
                raise ValueError("WDF_BIND_INFO2 cells do not point at the map's WDF stub globals")
        image.read(higher, 1)
        image.read(table, 8)
    return info


def loader_check(info, framework):
    """None if this framework binds the driver, else WdfBindClientHelper's reason."""
    major, minor, functions, structures = framework
    target = info["minor"]
    if info["major"] != major:
        return f"unsupported major version {info['major']}, expect {major}"
    if info["size"] == BIND_INFO_V1:
        return None if target <= minor else f"unsupported minor version {target}, expect {minor} or smaller"
    if info["size"] != BIND_INFO_V2:
        return f"unrecognized bind info, size {info['size']:#x}"
    minimum = info["minimum"]
    if minimum > target:
        return f"invalid bind info, target version {target}, minimum required version {minimum}"
    if minimum > minor:
        return f"unsupported minor version {minimum}, expect {minor} or smaller"
    if target < minor and (info["structures"] > structures or info["functions"] > functions):
        return "version mismatch: more functions or structures than the framework"
    if target > minor and (info["structures"] < structures or info["functions"] < functions):
        return "version mismatch on an older framework: fewer functions or structures than the framework"
    return None


def event_text(info, framework):
    """Insertion string of the Wdf01000 event 1 a rejected driver produces."""
    return f"Driver Version: {info['major']}.{info['minor']} Kmdf Lib. Version: {framework[0]}.{framework[1]}"


def verify(image_path, map_path=None):
    """Bind information of a driver built here; ValueError if it cannot load."""
    symbols = map_symbols(Path(map_path).read_text()) if map_path else None
    info = read_bind_info(Path(image_path).read_bytes(), symbols)
    rejected = [f"KMDF {framework[0]}.{framework[1]}: {reason}; event 1 \"{event_text(info, framework)}\""
                for framework in FRAMEWORKS if (reason := loader_check(info, framework))]
    if rejected:
        raise ValueError(f"{Path(image_path).name} cannot bind: " + "; ".join(rejected))
    expected = {"size": BIND_INFO_V2, "component": COMPONENT, "major": TARGET[0], "minor": TARGET[1],
                "minimum": TARGET[1], "functions": TARGET_FUNCTIONS,
                "function_count_cell": TARGET_FUNCTIONS, "structures": TARGET_STRUCTURES}
    wrong = {key: info.get(key) for key, value in expected.items() if info.get(key) != value}
    if wrong:
        raise ValueError(f"{Path(image_path).name}: unexpected KMDF bind information {wrong}")
    return {"size": hex(info["size"]), "version": f"{info['major']}.{info['minor']}",
            "minimum_version_required": info["minimum"], "functions": info["functions"],
            "structures": info["structures"], "map_checked": bool(symbols),
            "binds_to": [f"{major}.{minor}" for major, minor, _, _ in FRAMEWORKS]}


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--map", type=Path, help="linker map, to locate WdfBindInfo by symbol")
    args = parser.parse_args()
    try:
        print(json.dumps(verify(args.image, args.map), indent=2))
    except ValueError as error:
        raise SystemExit(str(error))


if __name__ == "__main__":
    main()
