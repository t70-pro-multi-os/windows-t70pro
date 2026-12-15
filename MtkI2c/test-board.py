#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Cross-check all populated stock I2C buses against QEMU-installed ACPI tables."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import runpy
import struct
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('dtb', type=Path)
    parser.add_argument('qemu', type=Path, help='normal boot verify-qemu.py output directory')
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[2]
    reader = runpy.run_path(str(root/'Platforms/Teclast/t70proPkg/Linux/platform-modules.py'))
    dtb = args.dtb.read_bytes()
    nodes, _ = reader['tree'](dtb)
    paths = [args.qemu/'installed-DSDT.bin', *sorted(args.qemu.glob('installed-SSDT-*.bin'))]
    aml = [path.read_bytes() for path in paths]
    assert all(len(data) == struct.unpack_from('<I', data, 4)[0] and sum(data) % 256 == 0 for data in aml)
    devices = {}
    names = set()
    for data in aml:
        for name in re.findall(rb'(\w{4})\x08_HID\x0dHANA6789\0', data):
            device = name.decode()
            assert device not in names
            names.add(device)
            command = ';'.join('evaluate \\_SB.' + device + '.' + key for key in ('_UID', '_CCA', '_CRS'))
            output = subprocess.check_output(['acpiexec', '-b', command, *paths], text=True, stderr=subprocess.STDOUT)
            assert not re.search(r'\bAE_[A-Z_]+\b', output), output
            uid, cca = [int(x, 16) for x in re.findall(r'\[Integer\] = ([0-9A-F]+)', output)]
            assert uid not in devices and cca == 0
            rows = re.findall(r'^\s*[0-9A-F]{4}: ((?:[0-9A-F]{2} )+)', output, re.M)
            devices[uid] = (device, bytes.fromhex(''.join(rows)))

    buses = []
    aliases = nodes['/aliases']['properties']
    for alias, path in sorted(aliases.items()):
        if not re.fullmatch('i2c[0-9]+', alias):
            continue
        node = path.rstrip(b'\0').decode()
        props = nodes[node]['properties']
        uid = int(alias[3:])
        clients = [p for p, info in nodes.items() if info['parent'] == node and info['enabled']]
        row = dict(alias=alias, node=node, clients=clients)
        if uid in devices:
            name, crs = devices.pop(uid)
            reg = reader['cells'](props['reg'])
            assert reg[::2] == [0]*4 and reg[3::4] == [4096, 128]
            kind, number, flags, unused = reader['cells'](props['interrupts'])
            assert (kind, flags, unused) == (0, 4, 0)
            assert reader['cells'](props['clock-div']) == [1]
            assert reader['cells'](props['clock-frequency']) == [400000]
            expected = b''.join(b'\x86\x09\x00\x01' + struct.pack('<II', reg[i], reg[i+2]) for i in (1, 5))
            expected += b'\x89\x06\x00\x01\x01' + struct.pack('<I', number + 32)
            assert crs.startswith(expected) and crs.endswith(b'\x79\x00'), (alias, crs.hex())
            row.update(device=name, mmio=hex(reg[1]), apdma=hex(reg[5]), gsiv=number + 32)
        else:
            assert not clients, (alias, clients)
        buses.append(row)
    assert not devices and len(buses) == 10, (devices.keys(), len(buses))
    assert {row['node'] for row in buses} == {p for p, info in nodes.items()
        if info['enabled'] and 'mediatek,mt6983-i2c' in info['compatible']}
    print(json.dumps(dict(dtb_sha256=hashlib.sha256(dtb).hexdigest(), buses=buses), indent=2))


if __name__ == '__main__':
    main()
