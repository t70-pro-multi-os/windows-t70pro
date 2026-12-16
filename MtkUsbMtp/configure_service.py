#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate the settings for one T70UsbMtp export directory."""
import argparse
from codecs import BOM_UTF16_LE
from pathlib import Path
import re
import uuid


KEY = r"HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Services\T70UsbMtp\Parameters"


def render_service(directory, serial, read_only=False, expand=False):
    if expand and directory != r"%ProgramData%\T70Transfer":
        raise ValueError("the expanded export directory must be %ProgramData%\\T70Transfer")
    if ((not expand and not re.match(r"^[A-Za-z]:[\\/]", directory))
            or any(ord(c) < 32 or c in '"<>|?*' for c in directory)
            or (not expand and ":" in directory[2:])
            or len(directory.encode("utf-16-le")) > 65526):
        raise ValueError("the export directory must be an absolute local Windows drive path")
    if not re.fullmatch(r"[A-Za-z0-9_-]{1,64}", serial):
        raise ValueError("the serial must contain 1–64 ASCII letters, numbers, hyphens or underscores")
    path = directory.replace("\\", "\\\\")
    export_value = ("hex(2):" + ",".join(
        f"{byte:02x}" for byte in (directory + "\0").encode("utf-16-le"))
        if expand else f'"{path}"')
    fields = ["Windows Registry Editor Version 5.00", "", f"[{KEY}]",
              f'"ExportDirectory"={export_value}', f'"Serial"="{serial}"',
              f'"ReadOnly"=dword:{int(read_only):08x}', "", ""]
    return BOM_UTF16_LE + "\r\n".join(fields).encode("utf-16-le")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    path = parser.add_mutually_exclusive_group(required=True)
    path.add_argument("--export-directory")
    path.add_argument("--programdata-transfer", action="store_true",
                      help="configure %ProgramData%\\T70Transfer as REG_EXPAND_SZ")
    parser.add_argument("--serial", help="reuse the device's existing MTP serial if configured")
    parser.add_argument("--read-only", action="store_true")
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    serial = args.serial if args.serial is not None else uuid.uuid4().hex
    try:
        directory = r"%ProgramData%\T70Transfer" if args.programdata_transfer else args.export_directory
        data = render_service(directory, serial, args.read_only, args.programdata_transfer)
        args.output.write_bytes(data)
    except (ValueError, OSError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
