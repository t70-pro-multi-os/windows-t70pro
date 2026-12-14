#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Decode the SMBIOS table an install stick saved (WOA-devices*.txt,
"==== SMBIOS" section: reg query ...\\mssmbios\\Data /v SMBiosData).

Prints the system (type 1), processor (type 4) and OEM (type 11) strings the
firmware handed to Windows.
"""
import re
import sys


def read_text(path):
    raw = open(path, 'rb').read()
    for enc in ('utf-16', 'utf-8', 'cp949'):
        try:
            text = raw.decode(enc)
            if 'SMBiosData' in text:
                return text
        except UnicodeDecodeError:
            pass
    sys.exit('no SMBiosData in ' + path)


def structures(data):
    # mssmbios RawSMBIOSData: 1 calling method, 2 version bytes, 1 DMI revision, 4 length.
    length = int.from_bytes(data[4:8], 'little')
    table, at = data[8:8 + length], 0
    while at + 4 <= len(table):
        kind, size = table[at], table[at + 1]
        end = table.index(b'\0\0', at + size) if table[at + size:at + size + 2] != b'\0\0' else at + size
        strings = [s.decode('ascii', 'replace') for s in table[at + size:end].split(b'\0') if s]
        yield kind, strings
        at = end + 2
        if kind == 127:
            break


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    match = re.search(r'SMBiosData\s+REG_BINARY\s+([0-9A-Fa-f]+)', read_text(sys.argv[1]))
    if not match:
        sys.exit('SMBiosData line not found')
    names = {1: 'system', 4: 'processor', 11: 'oem'}
    for kind, strings in structures(bytes.fromhex(match.group(1))):
        if kind in names:
            print(f'{names[kind]}:', ' / '.join(strings))


if __name__ == '__main__':
    main()
