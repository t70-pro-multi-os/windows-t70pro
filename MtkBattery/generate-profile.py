#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Extract the T70 Pro battery profile from the stock device tree.

The stock kernel loads battery ID 0 from the mt6358-gauge node of the
device tree (battery0-profile-t0..t5 with temperature-t0..t5) and only
falls back to the reference mtk_battery_table.h when the node has none.
The tablet's tree carries six 100-point tables; this script copies them and
derives the capacity the stock gauge uses: the depth at which the OCV
reaches vboot (QMAX_SEL=1), with vboot the OCV whose voltage under the
power-on system current (poweron-system-iboot) equals the minimum PMIC
voltage of the warmest table.
"""
from pathlib import Path
import hashlib, struct, sys

# sha256 of the six profile properties and the six temperatures, in order.
EXPECTED_TABLES_SHA256 = '5da7005f046f2f7234867ef35c8dbb2d4e0b72611d6a497ea3bb3f693b907eb3'
TABLE_COUNT = 6
POINTS = 100
# mt6358_battery uses table * TOTAL_BATTERY_NUMBER + battery_id.
BATTERY_VARIANTS = 4


def fdt_nodes(blob: bytes):
    magic, _, off_struct, off_strings = struct.unpack_from('>IIII', blob, 0)
    if magic != 0xd00dfeed:
        raise SystemExit('not a flattened device tree')
    pos, stack = off_struct, []
    while True:
        token = struct.unpack_from('>I', blob, pos)[0]
        pos += 4
        if token == 1:
            end = blob.index(b'\0', pos)
            stack.append((blob[pos:end].decode(), {}))
            pos = (end + 4) & ~3
        elif token == 2:
            name, node = stack.pop()
            yield '/'.join(n for n, _ in stack) + '/' + name, node
        elif token == 3:
            length, nameoff = struct.unpack_from('>II', blob, pos)
            pos += 8
            end = blob.index(b'\0', off_strings + nameoff)
            stack[-1][1][blob[off_strings + nameoff:end].decode()] = blob[pos:pos + length]
            pos = (pos + length + 3) & ~3
        elif token == 4:
            continue
        elif token == 9:
            return
        else:
            raise SystemExit(f'bad FDT token {token}')


def cells(value: bytes):
    return list(struct.unpack(f'>{len(value) // 4}i', value))


def warm_battery0(gauge, key):
    """Read the T0 entry for battery 0 from the stock per-profile matrix."""
    rows = cells(gauge[key + '-row'])
    cols = cells(gauge[key + '-col'])
    values = cells(gauge[key])
    if (rows != [BATTERY_VARIANTS] or len(cols) != 1 or cols[0] < TABLE_COUNT
            or len(values) != rows[0] * cols[0] or values[0] <= 0):
        raise SystemExit(f'invalid {key} matrix')
    return values[0]


def depth_at(table, predicate):
    """First depth (0.1 mAh) where predicate(OCV, R) reaches zero, interpolated."""
    previous = None
    for mah, ocv, res in table:
        value = predicate(ocv, res)
        if value <= 0:
            if previous is None:
                return mah
            pmah, pvalue = previous
            return pmah + (mah - pmah) * pvalue / (pvalue - value)
        previous = (mah, value)
    return table[-1][0]


def interpolate_ocv(table, depth):
    for (m1, v1, _), (m2, v2, _) in zip(table, table[1:]):
        if m1 <= depth <= m2:
            return v1 + (v2 - v1) * (depth - m1) / (m2 - m1)
    return table[-1][1]


def main():
    if len(sys.argv) != 3:
        raise SystemExit('usage: generate-profile.py <stock.dtb> <output.h>')
    blob = Path(sys.argv[1]).read_bytes()
    gauges = [node for path, node in fdt_nodes(blob)
              if node.get('compatible', b'').startswith(b'mediatek,mt6358-gauge')]
    if len(gauges) != 1:
        raise SystemExit(f'expected one mt6358-gauge node, found {len(gauges)}')
    gauge = gauges[0]
    if cells(gauge['active-table'])[0] != TABLE_COUNT:
        raise SystemExit('stock active-table changed')
    temperatures = [cells(gauge[f'temperature-t{i}'])[0] for i in range(TABLE_COUNT)]
    raw = [gauge[f'battery0-profile-t{i}'] for i in range(TABLE_COUNT)]
    digest = hashlib.sha256(b''.join(raw) + struct.pack('>6i', *temperatures)).hexdigest()
    if digest != EXPECTED_TABLES_SHA256:
        raise SystemExit(f'stock battery profile changed: {digest}')
    tables = []
    for index, value in enumerate(raw):
        if cells(gauge[f'battery0-profile-t{index}-num'])[0] != POINTS or \
           cells(gauge[f'battery0-profile-t{index}-col'])[0] != 3:
            raise SystemExit(f'profile t{index} is not 100 x 3')
        flat = cells(value)
        table = [tuple(flat[i:i + 3]) for i in range(0, len(flat), 3)]
        if len(table) != POINTS or any(table[i][0] >= table[i + 1][0] or
                                       table[i][1] < table[i + 1][1] for i in range(POINTS - 1)):
            raise SystemExit(f'profile t{index} is not monotonic')
        tables.append(table)
    iboot_ma = cells(gauge['poweron-system-iboot'])[0]
    if warm_battery0(gauge, 'g-pon-sys-iboot') != iboot_ma * 10:
        raise SystemExit('inconsistent battery-0 T0 power-on current')
    min_tenth_mv = warm_battery0(gauge, 'g-pmic-min-vol')
    # One value for every battery, temperature and charging power.
    pseudo100 = set(cells(gauge['g-fg-pseudo100']) + cells(gauge['g-fg-charge-pseudo100']))
    if len(pseudo100) != 1:
        raise SystemExit(f'pseudo100 differs between the tables: {sorted(pseudo100)}')
    # Battery 0 has one value for every temperature.
    warm_battery0(gauge, 'g-qmax-sys-vol')
    empty = set(cells(gauge['g-qmax-sys-vol'])[::BATTERY_VARIANTS])
    if len(empty) != 1 or cells(gauge['multi-temp-gauge0'])[0] != 1:
        raise SystemExit(f'system voltage differs between the temperatures: {sorted(empty)}')
    warm = tables[0]
    # V = OCV - I*R: the OCV at which the battery under iboot sits at the minimum.
    q_mah_tenth = round(depth_at(warm, lambda ocv, res:
                                 ocv - iboot_ma * res / 1000 - min_tenth_mv))
    cutoff_tenth_mv = round(interpolate_ocv(warm, q_mah_tenth))
    # Mean OCV over the usable depth: energy / charge.
    energy, steps = 0.0, 2000
    for step in range(steps):
        energy += interpolate_ocv(warm, q_mah_tenth * (step + 0.5) / steps)
    nominal_mv = round(energy / steps / 10)
    lines = [
        '/* SPDX-License-Identifier: GPL-2.0-only */',
        '/* T70 Pro stock fuel-gauge profile (battery ID 0), generated by',
        ' * generate-profile.py from the stock device tree mt6358-gauge node. */',
        '#ifndef MTK_BATTERY_STOCK_PROFILE_H',
        '#define MTK_BATTERY_STOCK_PROFILE_H',
        '#include "BatteryCore.h"',
        f'#define MTK_BATTERY_PROFILE_SOURCE_SHA256 "{digest}"',
        f'/* Depth at vboot (OCV {cutoff_tenth_mv / 10:.1f} mV), the stock QMAX_SEL=1 cut. */',
        f'#define MTK_BATTERY_PROFILE_Q_MAH_TENTH {q_mah_tenth}',
        f'#define MTK_BATTERY_PROFILE_CUTOFF_TENTH_MV {cutoff_tenth_mv}',
        f'#define MTK_BATTERY_PROFILE_NOMINAL_MV {nominal_mv}',
        '/* The part of that depth, in %, that stock shows as 100 % (g-fg-pseudo100). */',
        f'#define MTK_BATTERY_PROFILE_PSEUDO100 {pseudo100.pop()}',
        '/* A battery that a load pulls below this is empty for stock (g-qmax-sys-vol). */',
        f'#define MTK_BATTERY_PROFILE_SYSTEM_TENTH_MV {empty.pop()}',
        f'static const int32_t MtkBatteryProfileTemperatureC[{TABLE_COUNT}] = {{',
        '  ' + ', '.join(map(str, temperatures)),
        '};',
        '/* {depth 0.1 mAh, OCV 0.1 mV, resistance 0.1 mOhm} */',
        f'static const MTK_BATTERY_PROFILE_POINT MtkBatteryStockProfile[{TABLE_COUNT}][{POINTS}] = {{',
    ]
    for table in tables:
        lines.append('  {')
        lines.extend(f'    {{{mah}, {ocv}, {res}}},' for mah, ocv, res in table)
        lines.append('  },')
    lines.extend(['};', '#endif'])
    Path(sys.argv[2]).write_text('\n'.join(lines) + '\n')
    print(f'generated {sys.argv[2]}: {TABLE_COUNT}x{POINTS} points, Q={q_mah_tenth / 10:.1f} mAh, '
          f'cutoff {cutoff_tenth_mv / 10:.1f} mV, nominal {nominal_mv} mV, sha256={digest}')


if __name__ == '__main__':
    main()
