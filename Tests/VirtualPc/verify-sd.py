#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Stage the SD protection pair on a disposable virtual T70, then cold boot
twice with a writable synthetic Android LU2. No physical media are accepted."""
import argparse
import hashlib
import json
import re
import runpy
import sys
import tempfile
import time
from pathlib import Path

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import t70vm
from android_gpt import STOCK, make_ufs

RUN = runpy.run_path(str(HERE / 'run-t70.py'))
SETUP = runpy.run_path(str(HERE.parents[1] / 'Setup/build-signed-update.py'))
DEVICES = {'MtkUfs': 'HANA678B', 'EmuTpmNv': 'HANA67C0'}


def require(ok, reason):
    if not ok:
        raise RuntimeError(reason)


def fingerprint(path):
    with path.open('rb') as f:
        head = f.read(6 * 4096)
        f.seek(-5 * 4096, 2)
        return hashlib.sha256(head + f.read()).digest()


def boot(args, work, card, cycle):
    run = work / str(cycle)
    run.mkdir()
    files = {'t70/run.cmd': RUN['crlf'](HERE / 'guest/sd-protection.cmd')}
    if cycle == 1:
        files.update(RUN['tree'](args.kit, 't70/WoaUpdate/'))
    else:
        files['t70/out/T70TpmCheck.exe'] = args.probe
    card.write(files)
    require(hashlib.sha256(args.firmware.read_bytes()).digest() == args.digest, 'firmware changed between boots')
    vm = RUN['board'](args, run, card.image, work / 'board.json')
    start, note, source = time.monotonic(), -60, None
    try:
        while vm.wait(5):
            elapsed = int(time.monotonic() - start)
            if any(event == 'SHUTDOWN' and info.get('guest') for _, event, info in vm.events):
                break
            require(not any(event == 'RESET' for _, event, _ in vm.events), 'unexpected guest reset')
            require(elapsed < args.timeout, 'guest timeout')
            if elapsed - note >= 60:
                # Only public readiness/command counters and LOAD_SOURCE. Never read the NV slots.
                values = re.findall(r'0x([0-9a-fA-F]{8})', vm.monitor('xp /6wx 0x43f62020'))
                if len(values) == 6:
                    state, status, _, _, commands, source = (int(x, 16) for x in values)
                    print(f'boot {cycle}, {elapsed}s, state {state}/{status}, commands {commands}, '
                          f'NV source {source}', flush=True)
                note = elapsed
        else:
            raise RuntimeError('QEMU stopped without guest shutdown')
        if cycle != 1:
            stats = next(node['stats'] for node in vm.qmp('query-blockstats') if node.get('node-name') == 'ufsmedium')
            print('UFS', {k: stats[k] for k in ('rd_bytes', 'wr_operations', 'unmap_operations')}, flush=True)
            require(stats['rd_bytes'] > 0 and not stats['wr_operations'] and not stats['unmap_operations'],
                    'UFS was not read or received a write or UNMAP command')
    finally:
        vm.stop()
    card.read(run, only={'t70tpmcheck.txt', 'phase.txt', 'install.txt', 'disks.txt'})
    phase = (run / 'phase.txt').read_text().strip()
    if cycle == 1:
        require(phase == 'install_rc=0', f'installer failed, {phase}')
        print('SD driver set staged', flush=True)
        return
    if 'ps_rc=0' not in phase and (run / 'disks.txt').is_file():
        print((run / 'disks.txt').read_text(encoding='cp949', errors='replace')[-640:], flush=True)
    tpm = (run / 'T70TpmCheck.txt').read_text()
    if 'tpm_rc=0' not in phase:
        print(tpm, flush=True)
    require('tpm_rc=0' in phase and 'ps_rc=0' in phase and 'T70CheckMask=0' in tpm, phase)
    require('Manufacturer=0x454d5520' in tpm and 'TPM_RC=0x00000000' in tpm and
            tpm.count('ProblemCode=0 ') == 2 and 'Errors=0 ' in tpm and 'Refusals=0 ' in tpm and
            'Status=0 ' in tpm and re.search(r'^Result=[12] ', tpm, re.M), 'TPM or NV device error')
    require(cycle != 3 or source == 2, 'firmware did not load NV from SD after power-off')
    observed = json.loads((run / 'disks.txt').read_text())
    require(observed['Versions'] == args.versions, f"unexpected installed versions {observed['Versions']}")
    disks = observed['Disks']
    require(any(d['BusType'] == 'UFS' and d['IsReadOnly'] and not d['IsBoot'] and not d['IsSystem']
                and d['PartitionStyle'] == 'GPT' and d['NumberOfPartitions'] == len(STOCK)
                and d['Size'] == 127959826432 and d['LogicalSectorSize'] == 4096 for d in disks),
            'protected Android LU2 was not enumerated read-only')
    require(any(d['BusType'] == 'SD' and d['IsSystem'] and d['IsBoot'] and not d['IsReadOnly']
                for d in disks), 'expected boot and system partitions on the writable SD card')
    print('TPM devices started, public manufacturer read succeeded, installed disks and drivers', observed, flush=True)
    # Provisioning is asynchronous. Its readiness is separate from transport
    # health, and one slow first boot must not skip the cold-start check.
    ready = observed.get('Readiness')
    if cycle == 3:
        require(ready and ready['ReturnValue'] == 0 and ready['IsReady'] is True,
                f'Windows TPM readiness has not been confirmed: {ready}')


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    for option in ('card', 'board', 'qemu', 'firmware', 'kit', 'probe'):
        ap.add_argument('--' + option, type=Path, required=True)
    ap.add_argument('--installer-sha256', help='independently verified Install.cmd hash for a previous set')
    ap.add_argument('--timeout', type=int, default=1500, help='seconds per boot')
    ap.add_argument('--accel', default='hvf', choices=('hvf', 'tcg'))
    args = ap.parse_args()
    args.qemu = args.qemu.resolve()
    require(args.card.is_file() and args.firmware.is_file() and args.probe.is_file(), 'need a card file, firmware and probe')
    with args.card.open('rb') as f:
        require(f.read(4) == b'QFI\xfb', 'card must be a serviced QCOW2 base')
    data, count = SETUP['INDEX']['build_index'](args.kit)
    require(data == (args.kit / 'Files.sha256').read_bytes() and count == 2, 'invalid driver set')
    # Files.sha256 covers the packages and certificates. Pin the installer
    # separately, including when replaying a set from an earlier revision.
    expected = args.installer_sha256
    if expected is None:
        expected = hashlib.sha256((SETUP['SETUP'] / 'WoaUpdate/Install.cmd').read_bytes()).hexdigest()
    launcher = args.kit / 'Install.cmd'
    require(not launcher.is_symlink() and hashlib.sha256(launcher.read_bytes()).hexdigest() == expected,
            'unexpected installer')
    packages = SETUP['set_versions'](args.kit / 'Drivers')
    require(set(packages) == DEVICES.keys(), 'only the SD protection set can run here')
    args.versions = {device: packages[name][0].split(',')[1] for name, device in DEVICES.items()}
    board = json.loads(args.board.read_text())
    require(board[:2] == ['-M', 't70-test'] and '-drive' not in board and '-blockdev' not in board, 'need a bare t70-test board')
    board[board.index('-kernel') + 1] = str(args.firmware.resolve())
    args.digest = hashlib.sha256(args.firmware.read_bytes()).digest()
    print('testing firmware', args.digest.hex(), 'and drivers', args.versions, flush=True)
    with tempfile.TemporaryDirectory(prefix='t70-sd-') as tmp:
        work = Path(tmp)
        card_image = work / 'sd.qcow2'
        t70vm.overlay(args.card, card_image)
        card = t70vm.Card(card_image, work)
        description = work / 'board.json'
        args.board_arg = []
        description.write_text(json.dumps(board))
        boot(args, work, card, 1)
        # Only the updated miniport should see LU2. The backend itself is writable.
        disk = work / 'ufs.img'
        make_ufs(disk)
        expected = fingerprint(disk)
        board[1] += ',ufs=on'
        description.write_text(json.dumps(board))
        args.board_arg = ['-blockdev', json.dumps({'driver': 'file', 'node-name': 'ufs-file', 'filename': str(disk)}),
                          '-blockdev', json.dumps({'driver': 'raw', 'node-name': 'ufsmedium', 'file': 'ufs-file'}),
                          '-device', 'ufs-lu,id=ufslu2,drive=ufsmedium,bus=ufs0,lun=2']
        for cycle in (2, 3):
            boot(args, work, card, cycle)
            require(fingerprint(disk) == expected, 'Android GPT changed')
    print('SD protection and TPM cold start passed')


if __name__ == '__main__':
    main()
