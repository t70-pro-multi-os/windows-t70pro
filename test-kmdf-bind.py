#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check kmdf_bind.py against the framework's bind rules on synthetic PE images.

--accept IMAGE and --reject IMAGE also check linked drivers: an accepted image
must bind to every supported framework, a rejected one to none.
"""
import argparse
import struct
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import kmdf_bind  # noqa: E402

BASE = 0x140000000
RDATA, DATA = 0x1000, 0x2000
# Cells of the stub globals inside .data, after the bind information.
CELLS = {"WdfMinimumVersionRequired": 0x80, "WdfClientVersionHigherThanFramework": 0x84,
         "WdfFunctionCount": 0x88, "WdfStructureCount": 0x8C, "WdfStructures": 0x90}


def pe_image(size=0x58, major=1, minor=33, minimum=33, functions=458, count_cell=458,
             structures=81, component="KmdfLibrary"):
    """A minimal ARM64 PE32+ image holding one WDF_BIND_INFO(2) and its cells."""
    rdata = (component + "\0").encode("utf-16-le").ljust(0x200, b"\0")
    data = bytearray(0x200)
    struct.pack_into("<IIQIIIIQQ", data, 0, size, 0, BASE + RDATA, major, minor, 0, functions, 0, 0)
    struct.pack_into("<5Q", data, 0x30, *(BASE + DATA + offset for offset in CELLS.values()))
    struct.pack_into("<IIII", data, 0x80, minimum, 0, count_cell, structures)
    header = bytearray(0x400)
    header[:2] = b"MZ"
    struct.pack_into("<I", header, 0x3C, 0x40)
    header[0x40:0x44] = b"PE\0\0"
    struct.pack_into("<HHIIIHH", header, 0x44, 0xAA64, 2, 0, 0, 0, 0xF0, 0x22)
    struct.pack_into("<H", header, 0x58, 0x20B)
    struct.pack_into("<Q", header, 0x58 + 24, BASE)
    for index, (name, rva, raw) in enumerate(((b".rdata", RDATA, 0x400), (b".data", DATA, 0x600))):
        struct.pack_into("<8sIIII", header, 0x58 + 0xF0 + 40 * index, name, 0x200, rva, 0x200, raw)
    return bytes(header) + rdata + bytes(data)


def link_map(**moved):
    """lld-link style map lines for the stub globals of pe_image()."""
    addresses = {"WdfBindInfo": BASE + DATA, **{name: BASE + DATA + offset for name, offset in CELLS.items()}}
    addresses.update(moved)
    return "\n".join(f" 0002:{address - BASE - DATA:08x}       {name}    {address:016x}     stub.obj"
                     for name, address in addresses.items())


def check(condition, message):
    if not condition:
        raise AssertionError(message)


def rejects(info, framework, text):
    reason = kmdf_bind.loader_check(info, framework)
    check(reason is not None and text in reason, (framework, info, reason))


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--accept", type=Path, action="append", default=[])
    parser.add_argument("--reject", type=Path, action="append", default=[])
    args = parser.parse_args()
    v133, v135 = kmdf_bind.FRAMEWORKS
    cases = 0

    # A driver built with KMDF_VERSION_MINOR=33 binds to 1.33 and to newer frameworks.
    good = kmdf_bind.read_bind_info(pe_image(), kmdf_bind.map_symbols(link_map()))
    check(good["minimum"] == 33 and good["component"] == "KmdfLibrary", good)
    check(kmdf_bind.read_bind_info(pe_image()) == good, "component search and map disagree")
    for framework in kmdf_bind.FRAMEWORKS:
        check(kmdf_bind.loader_check(good, framework) is None, framework)
    cases += 3

    # Without KMDF_VERSION_MINOR, wdffuncenum.h leaves the minimum at (ULONG)-1:
    # every framework rejects it, and the event names only the target version.
    unset = kmdf_bind.read_bind_info(pe_image(minimum=0xFFFFFFFF))
    for framework in kmdf_bind.FRAMEWORKS:
        rejects(unset, framework, "target version 33, minimum required version 4294967295")
    check(kmdf_bind.event_text(unset, v135) == "Driver Version: 1.33 Kmdf Lib. Version: 1.35", "event text")
    cases += 3

    # A minimum above the framework or the target, an unknown size, another major version.
    rejects(kmdf_bind.read_bind_info(pe_image(minor=35, minimum=35)), v133, "unsupported minor version 35")
    rejects(kmdf_bind.read_bind_info(pe_image(minimum=34)), v135, "minimum required version 34")
    rejects(kmdf_bind.read_bind_info(pe_image(size=0x40)), v135, "size 0x40")
    rejects(kmdf_bind.read_bind_info(pe_image(major=2)), v135, "major version 2")
    cases += 4

    # WDF_BIND_INFO (v1) has no minimum: its target must not be newer than the framework.
    v1 = kmdf_bind.read_bind_info(pe_image(size=0x30))
    check("minimum" not in v1 and kmdf_bind.loader_check(v1, v135) is None, v1)
    rejects(kmdf_bind.read_bind_info(pe_image(size=0x30, minor=36)), v135, "unsupported minor version 36")
    cases += 2

    # Function and structure counts against older and newer frameworks.
    newer = kmdf_bind.read_bind_info(pe_image(minor=36))
    check(kmdf_bind.loader_check(newer, v135) is None, newer)
    rejects(kmdf_bind.read_bind_info(pe_image(minor=36, functions=400)), v135, "older framework")
    rejects(kmdf_bind.read_bind_info(pe_image(structures=90)), v135, "more functions or structures")
    check(kmdf_bind.loader_check(kmdf_bind.read_bind_info(pe_image(structures=90)), v133) is None, "same version")
    cases += 4

    # The map must name the cells the bind information points at.
    try:
        kmdf_bind.read_bind_info(pe_image(), kmdf_bind.map_symbols(
            link_map(WdfMinimumVersionRequired=BASE + DATA + 0x98)))
    except ValueError as error:
        check("do not point at the map" in str(error), error)
    else:
        raise AssertionError("moved minimum cell accepted")
    cases += 1

    # verify(): the build gate, on files.
    with tempfile.TemporaryDirectory(prefix="kmdf-bind-") as temporary:
        folder = Path(temporary)
        (folder / "good.sys").write_bytes(pe_image())
        (folder / "good.map").write_text(link_map())
        (folder / "unset.sys").write_bytes(pe_image(minimum=0xFFFFFFFF))
        report = kmdf_bind.verify(folder / "good.sys", folder / "good.map")
        check(report["minimum_version_required"] == 33 and report["map_checked"], report)
        try:
            kmdf_bind.verify(folder / "unset.sys")
        except ValueError as error:
            check("KMDF 1.35" in str(error) and "Kmdf Lib. Version: 1.35" in str(error), error)
        else:
            raise AssertionError("driver without KMDF_VERSION_MINOR accepted")
    cases += 2

    for image in args.accept:
        kmdf_bind.verify(image)
        cases += 1
    for image in args.reject:
        info = kmdf_bind.read_bind_info(image.read_bytes())
        check(all(kmdf_bind.loader_check(info, framework) for framework in kmdf_bind.FRAMEWORKS), image)
        cases += 1
    print(f"KMDF bind checks passed: {cases}")


if __name__ == "__main__":
    main()
