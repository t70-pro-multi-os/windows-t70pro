#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Test T70 Windows CPU cooling using its real sensor and PEP drivers in QEMU."""
import argparse
import csv
import hashlib
import json
import runpy
import sys
import tempfile
import time
from pathlib import Path

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import t70vm

RUN = runpy.run_path(str(HERE / 'run-t70.py'))
# Duration, board, hottest LVTS site. Inputs are tenths of a degree C.
# Keep the board below the emergency trip even when testing the chip ceiling.
STEPS = [(15, 450, 650), (15, 615, 680), (45, 640, 680), (15, 450, 680),
         (15, 450, 755), (15, 450, 770), (15, 450, 800), (15, 450, 830), (15, 450, 845),
         (15, 450, 850), (15, 450, 930), (15, 450, 860), (15, 450, 850),
         (15, 450, 800), (20, 450, 650)]


def require(ok, message):
    if not ok:
        raise ValueError(message)


def check(path):
    """Check settled limits, independent of whether the guest was busy."""
    with path.open(encoding='utf-8-sig', newline='') as stream:
        rows = list(csv.DictReader(stream))
    require(rows, 'No clock samples')
    require(all(r['soc'] != '?' and r['board'] != '?' for r in rows), 'A sensor was unavailable')
    times = [int(row['ms']) for row in rows]
    require(all(0 < b - a < 5000 for a, b in zip(times, times[1:])), 'Invalid or missing time samples')
    limits = []
    cursor = 0
    for duration, board, soc in STEPS:
        def seen(i):
            return (abs(float(rows[i]['board']) * 10 - board) < 2 and
                    abs(float(rows[i]['soc']) * 10 - soc) < 2)

        while cursor < len(rows) and not seen(cursor):
            cursor += 1
        first = cursor
        while cursor < len(rows) and seen(cursor):
            cursor += 1
        label = f'board {board/10:.1f} C, chip {soc/10:.1f} C'
        require(cursor - first >= 5 and times[cursor-1] - times[first] >= (duration - 6) * 1000,
                f'Missing plateau at {label}')
        # Only compare the last three samples after the response has settled.
        end = rows[cursor-3:cursor]
        caps = [(int(v['hi0']) / 748, int(v['hi1']) / 2200) for v in end]
        print(label, 'limits', *(f'{x:.1%}' for x in caps[-1]), 'selected kHz', end[-1]['sel0'], end[-1]['sel1'])
        if soc >= 850:
            require(all((r['hi0'], r['hi1'], r['sel0'], r['sel1']) ==
                        ('187', '725', '500000', '725000') for r in end),
                    f'Not at the lowest OPP on both clusters at {label}')
        if board == 640:
            require(all(0.45 < c < 0.95 for pair in caps for c in pair),
                    'Board cooling did not settle at an intermediate limit')
        if soc <= 680 and board == 450:
            require(all(c >= 0.98 for pair in caps for c in pair),
                    f'Thermal ceiling did not clear at {label}')
        if board == 450 and soc == 800:
            require(all(0.51 <= c <= 0.61 for pair in caps for c in pair),
                    f'Unexpected ceiling on heating or cooling at {label}')
        limits.append(caps[-1])
    for cluster in (0, 1):
        slope = [pair[cluster] for pair in limits[4:10]]
        require(all(a > b for a, b in zip(slope, slope[1:])), f'Not a gradual drop on cluster {cluster}: {slope}')
    print(f'PASS {len(rows)} samples, both cluster ceilings, hot hold and recovery')


def run(args, root):
    require(args.card.is_file() and args.firmware.is_file(), 'Regular image files only')
    with args.card.open('rb') as card_file:
        require(card_file.read(4) == b'QFI\xfb', 'Use an installed qcow2 Windows card')
    board = json.loads(args.board.read_text())
    require(board[board.index('-M') + 1].split(',')[0] == 't70-test', 'Expected the virtual T70 board')
    require('-drive' not in board and '-blockdev' not in board, 'Use the disk-free LK handoff')
    board[board.index('-kernel') + 1] = str(args.firmware.resolve())
    desc = root / 'board.json'
    desc.write_text(json.dumps(board))
    disk = root / 'card.qcow2'
    t70vm.overlay(args.card, disk)
    card = t70vm.Card(disk, root)
    duration = sum(t[0] for t in STEPS) + 10
    plan = (r'run powershell -NoProfile -NonInteractive -ExecutionPolicy Bypass -File %T70%\thermal.ps1 '
            + str(duration) + '\r\nshutdown\r\n')
    card.write({'t70/plan.txt': plan.encode('ascii'),
                't70/Collect-T70Cpu.ps1': RUN['crlf'](HERE.parents[1] / 'Tools/Collect-T70Cpu.ps1'),
                **{'t70/' + f: RUN['crlf'](HERE / 'guest' / f) for f in ('run.cmd', 'steps.ps1', 'thermal.ps1')}})
    require(hashlib.sha256(args.firmware.read_bytes()).hexdigest() == args.sha256.lower(), 'Firmware digest mismatch')
    args.board_arg = []
    vm = RUN['board'](args, root, disk, desc)
    start = time.monotonic()
    kernel = ready = None
    last = next_change = phase = 0
    off = False
    try:
        while vm.wait(0.5 if ready else 3):
            now = time.monotonic()
            require(now - start <= args.timeout, 'Thermal test timed out')
            for _, event, info in vm.events:
                require(event != 'RESET', 'Unexpected guest reset')
                if event == 'SHUTDOWN' and info.get('guest'):
                    off = True
            vm.events.clear()
            if off:
                break
            if kernel is None and RUN['clock'](vm):
                kernel = now
                print('Windows kernel running', flush=True)
            # Card.read briefly pauses QEMU. Do not interrupt firmware I/O.
            if kernel and not ready and now - kernel > 200 and now - last > 3:
                last = now
                card.read(root, vm, only={'ready.txt'})
                if (root / 'ready.txt').is_file() and (root / 'ready.txt').stat().st_size:
                    next_change = ready = time.monotonic()
            if ready and phase < len(STEPS) and time.monotonic() >= next_change:
                seconds, board_dc, soc_dc = STEPS[phase]
                for prop, value in (('board-dc', board_dc), ('soc-dc', soc_dc)):
                    vm.qmp('qom-set', path='/machine', property=prop, value=value)
                print('Temperature step', phase + 1, 'of', len(STEPS), board_dc, soc_dc, flush=True)
                next_change += seconds
                phase += 1
    finally:
        vm.stop()
    card.read(root, only={'samples.csv', 'run-1.txt', 'agent.log'})
    log = root / 'agent.log'
    require(off and phase == len(STEPS) and log.is_file() and 'returned 0' in log.read_text(),
            'Incomplete thermal run. Check the collector and battery settings of t70agent.')
    if args.csv:
        with args.csv.open("xb") as output:
            output.write((root / "samples.csv").read_bytes())
    check(root / 'samples.csv')


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    for name in ('board', 'firmware', 'card', 'qemu'):
        ap.add_argument('--' + name, type=Path, required=True)
    ap.add_argument('--sha256', required=True)
    ap.add_argument("--csv", type=Path, help="save numeric samples to a new CSV file")
    ap.add_argument('--timeout', type=int, default=1800)
    ap.add_argument('--accel', choices=('hvf', 'tcg'), default='hvf')
    args = ap.parse_args()
    args.qemu = args.qemu.resolve()
    with tempfile.TemporaryDirectory(prefix='t70-temp-') as tmp:
        run(args, Path(tmp))


if __name__ == '__main__':
    main()
