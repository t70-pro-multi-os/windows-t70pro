#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate the settings for one T70UsbMtp export directory."""
import argparse
from codecs import BOM_UTF16_LE
from pathlib import Path
import re
import uuid


KEY = r"HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Services\T70UsbMtp\Parameters"


def render_service(directory, serial, read_only=False):
    if (not re.match(r"^[A-Za-z]:[\\/]", directory)
            or any(ord(c) < 32 or c in '"<>|?*' for c in directory)
            or ":" in directory[2:] or len(directory.encode("utf-16-le")) > 65526):
        raise ValueError("the export directory must be an absolute local Windows drive path")
    if not re.fullmatch(r"[A-Za-z0-9_-]{1,64}", serial):
        raise ValueError("the serial must contain 1–64 ASCII letters, numbers, hyphens or underscores")
    path = directory.replace("\\", "\\\\")
    fields = ["Windows Registry Editor Version 5.00", "", f"[{KEY}]",
              f'"ExportDirectory"="{path}"', f'"Serial"="{serial}"',
              f'"ReadOnly"=dword:{int(read_only):08x}', "", ""]
    return BOM_UTF16_LE + "\r\n".join(fields).encode("utf-16-le")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--export-directory", required=True)
    parser.add_argument("--serial", help="reuse the device's existing MTP serial if configured")
    parser.add_argument("--read-only", action="store_true")
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    serial = args.serial if args.serial is not None else uuid.uuid4().hex
    try:
        data = render_service(args.export_directory, serial, args.read_only)
        args.output.write_bytes(data)
    except (ValueError, OSError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
