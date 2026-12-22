#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the stock battery profile against the stock device tree and run the
battery and charger cores under ASan/UBSan."""
from pathlib import Path
import argparse, hashlib, json, os, runpy, struct, subprocess, tempfile

# analysis/stock-fdt/effective.dtb, the device tree the stock kernel boots
# with (as in Platforms/Teclast/t70proPkg/Tests/verify-stock-power-binary.py).
EFFECTIVE_DTB_SHA256 = 'a3dd45e28ee284f1995374091eca9634f68c88dfddc5ecd27a37cdcc877dd391'


def run_test(compiler, directory, name, sources, includes):
    executable = directory / name
    subprocess.run([
        compiler, '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
        '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
        *[f'-I{path}' for path in includes], *[str(path) for path in sources],
        '-o', str(executable)], check=True)
    return subprocess.check_output([str(executable)], text=True).strip()


def check_power_tables(battery, blob):
    profile = runpy.run_path(str(battery / 'generate-profile.py'))
    gauge, = (props for _, props in profile['fdt_nodes'](blob)
              if props.get('compatible', b'').startswith(b'mediatek,mt6358-gauge'))
    read = profile['warm_battery0']
    for key, expected in [('g-pmic-min-vol', 34500), ('g-pon-sys-iboot', 5000)]:
        assert read(gauge, key) == expected
        assert read({**gauge, key: struct.pack('>I', expected + 1) + gauge[key][4:]}, key) == expected + 1
        for change in ({key: gauge[key][4:]}, {key + '-row': struct.pack('>I', 1)},
                       {key + '-col': struct.pack('>I', 5)}, {key: bytes(4) + gauge[key][4:]}):
            try:
                read({**gauge, **change}, key)
            except SystemExit as exc:
                assert str(exc) == f'invalid {key} matrix'
            else:
                raise AssertionError(f'accepted malformed {key}')
    return {'pmic_min_tenth_mv': read(gauge, 'g-pmic-min-vol'),
            'power_on_tenth_ma': read(gauge, 'g-pon-sys-iboot')}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--report', type=Path)
    parser.add_argument('--dtb', type=Path)
    args = parser.parse_args()
    battery = Path(__file__).resolve().parent
    root = battery.parents[1]
    dtb = args.dtb or root.parent / 'analysis/stock-fdt/effective.dtb'
    compiler = os.environ.get('CC', 'gcc')
    include = root / 'Silicon/MediaTek/MediaTekPkg/Include'

    with tempfile.TemporaryDirectory(prefix='mtk-battery-core-') as directory:
        temp = Path(directory)
        if dtb.is_file():
            digest = hashlib.sha256(dtb.read_bytes()).hexdigest()
            if digest != EFFECTIVE_DTB_SHA256:
                raise SystemExit(f'stock device tree changed: {digest}')
            generated = temp / 'StockProfile.h'
            generator = subprocess.run([
                'python3', '-I', str(battery / 'generate-profile.py'), str(dtb), str(generated)],
                check=True, capture_output=True, text=True).stdout.strip()
            if generated.read_bytes() != (battery / 'StockProfile.h').read_bytes():
                raise SystemExit('checked-in stock profile does not match the stock device tree')
            profile = {'status': 'passed', 'dtb': 'analysis/stock-fdt/effective.dtb',
                       'sha256': digest, 'generator': generator,
                       'boot_profile': check_power_tables(battery, dtb.read_bytes())}
        else:
            profile = {'status': 'skipped', 'reason': f'{dtb} not present'}
        battery_output = run_test(compiler, temp, 'MtkBatteryCoreTest',
            [battery / 'BatteryCore.c', battery / 'BatteryCoreTest.c'], [battery])
        charger_output = run_test(compiler, temp, 'MtkChargerCoreTest',
            [battery / 'ChargerCore.c', battery / 'ChargerCoreTest.c'], [battery, include])

    report = {
        'status': 'passed',
        'battery_core': battery_output,
        'charger_core': charger_output,
        'stock_profile': profile,
        'scope': 'battery profile interpolation, IR-compensated OCV anchor, coulomb '
                 'integration, UI percentage, cycle count and status; SC89890H policy, '
                 'BC1.2, private settings and verification against a register model, under '
                 'ASan/UBSan. PMIC, I2C, GPIO and Windows class APIs are not exercised.',
    }
    if args.report:
        args.report.parent.mkdir(parents=True, exist_ok=True)
        args.report.write_text(json.dumps(report, indent=2) + '\n')
    print(battery_output)
    print(charger_output)
    print('stock profile parity ' + profile['status'] +
          (': ' + profile['sha256'] if profile['status'] == 'passed' else ''))


if __name__ == '__main__':
    main()
