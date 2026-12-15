#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate a Windows USBFN MTP composition as a registry import file."""

import argparse
from codecs import BOM_UTF16_LE
from pathlib import Path
import struct

USBFN_KEY = r"HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Control\USBFN"
CONFIGURATION = "MtkUsbMtp"
INTERFACE = "MtkUsbMtp"
INTERFACE_GUID = "{970AF48D-8898-412F-A0CF-AADF96F4363A}"

EP_INTERRUPT_PACKET = 28
# UFX 10.0.26100.1 consumes this bit for interrupt descriptors. It keeps
# the remaining packet size at both speeds (see CONFIGURATION.md).
UFX_KEEP_INTERRUPT_PACKET = 0x0080


def interface_descriptor():
    interface = bytes((9, 4, 0, 0, 3, 0x06, 0x01, 0x01, 0))
    # UFX resolves the bulk size from the negotiated bus speed. Use its
    # USB 2.0 high-speed size in the initial template.
    bulk_out = struct.pack("<BBBBHB", 7, 5, 0x01, 2, 512, 0)
    bulk_in = struct.pack("<BBBBHB", 7, 5, 0x81, 2, 512, 0)
    interrupt_in = struct.pack(
        "<BBBBHB", 7, 5, 0x82, 3, UFX_KEEP_INTERRUPT_PACKET | EP_INTERRUPT_PACKET, 6
    )
    return interface + bulk_out + bulk_in + interrupt_in


def parse_usb_id(value):
    try:
        number = int(value, 16 if value.lower().startswith("0x") else 10)
    except ValueError:
        raise argparse.ArgumentTypeError("use a decimal or 0x-prefixed USB ID") from None
    if not 0 <= number <= 0xFFFF:
        raise argparse.ArgumentTypeError("USB IDs must fit in 16 bits")
    return number


def registry_string(value):
    # A USB string descriptor has a one-byte length and a two-byte header.
    if not value or any(ord(char) < 32 for char in value) or len(value.encode("utf-16-le")) > 252:
        raise ValueError("device strings must contain 1–126 UTF-16 code units without control characters")
    return value.replace("\\", "\\\\").replace('"', '\\"')


def render_registry(vid, pid, manufacturer, product):
    if not 1 <= vid <= 0xFFFF or not 0 <= pid <= 0xFFFF:
        raise ValueError("provide a nonzero 16-bit board VID and a 16-bit board PID")
    manufacturer = registry_string(manufacturer)
    product = registry_string(product)
    interfaces = (INTERFACE + "\0\0").encode("utf-16-le").hex(",")
    descriptor = interface_descriptor().hex(",")

    lines = [
        "Windows Registry Editor Version 5.00",
        "",
        # The prepared UFX opens Default before applying the OEM values.
        # A section with no values creates the key and preserves existing data.
        rf"[{USBFN_KEY}\Default]",
        "",
        rf"[{USBFN_KEY}\Configurations\{CONFIGURATION}]",
        f'"InterfaceList"=hex(7):{interfaces}',
        "",
        rf"[{USBFN_KEY}\Interfaces\{INTERFACE}]",
        f'"InterfaceGUID"="{INTERFACE_GUID}"',
        f'"InterfaceDescriptor"=hex:{descriptor}',
        '"ClassEndpointRequestEnabled"=dword:00000000',
        "",
        f"[{USBFN_KEY}]",
        f'"idVendor"=dword:{vid:08x}',
        f'"idProduct"=dword:{pid:08x}',
        f'"ManufacturerString"="{manufacturer}"',
        f'"ProductString"="{product}"',
        '"IncludeDefaultCfg"=dword:00000000',
        '"ClassEndpointRequestEnabled"=dword:00000000',
        f'"CurrentConfiguration"="{CONFIGURATION}"',
        "",
        "",
    ]
    return BOM_UTF16_LE + "\r\n".join(lines).encode("utf-16-le")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--vid", type=parse_usb_id, required=True)
    parser.add_argument("--pid", type=parse_usb_id, required=True)
    parser.add_argument("--manufacturer", required=True)
    parser.add_argument("--product", required=True)
    parser.add_argument("--output", type=Path, required=True, help="destination .reg file")
    args = parser.parse_args()
    try:
        registry = render_registry(args.vid, args.pid, args.manufacturer, args.product)
        args.output.write_bytes(registry)
    except (ValueError, OSError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
