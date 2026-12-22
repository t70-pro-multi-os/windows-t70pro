#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run driver sets on the virtual T70: Windows from the base image starts on
the t70-test board from the SD card behind MSDC1, with the product firmware
and its complete ACPI tables, and the set's own Install.cmd installs it.

    python3 run-t70.py --base BASE --qemu qemu-t70 --board board.json --set SET --out NEW_FOLDER

BASE is the folder of make-base.py, SET a folder with WoaUpdate (several
--set are installed one after the other, each followed by a restart). The
first set's boot drivers are added offline as on the tablet: the kit builder
(Setup/make-kit.py) makes the payload and the kit's WoaSetup.cmd adds it with
DISM in the ISO's Setup Windows PE (stock machine; kept in BASE/sets).

NEW_FOLDER gets, for every "collect" of the plan, a folder with the device
nodes, drivers, packages, logs and dumps (guest/steps.ps1), the screenshots,
and summary.txt with one line per driver of the sets.
"""
import argparse
import hashlib
import json
import re
import runpy
import shutil
import struct
import subprocess
import sys
import time
from pathlib import Path

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import t70vm  # noqa: E402

SETUP = HERE.parent.parent / 'Setup'


def crlf(path):
    return path.read_bytes().replace(b'\r\n', b'\n').replace(b'\n', b'\r\n')


def tree(folder, prefix):
    return {prefix + p.relative_to(folder).as_posix(): p for p in Path(folder).rglob('*') if p.is_file()}


# ---- the set's boot drivers, offline --------------------------------------
def kit_payload(update, everything, work):
    """payload of the owner's kit for the set; without everything only the
    packages its Setup Windows PE gets (USB, UFS, pins, I2C, battery, SD, touch)."""
    kit = runpy.run_path(str(SETUP / 'make-kit.py'), run_name='kit')
    drivers = update / 'Drivers'
    packages = kit['signed_packages'](drivers)
    names = list(packages) if everything else kit['winpe_packages'](drivers, packages)
    signed = work / 'signed'
    for name in names:
        shutil.copytree(drivers / name, signed / name)
    certs = []
    for cer in sorted((update / 'Certs').glob('*.cer')):
        shutil.copyfile(cer, signed / cer.name)
        issuer, subject = kit['cert_names'](cer.read_bytes())
        certs.append(('ROOT' if issuer == subject else 'TrustedPublisher', cer.read_bytes()))
    t70vm.run(sys.executable, '-B', SETUP / 'make-kit.py', '--drivers', signed, '--out', work / 'kit')
    files = tree(work / 'kit/payload', 't70/WOA/')
    files['t70/WOA/trust-pe.reg'] = kit['reg_file']('HKEY_LOCAL_MACHINE\\SOFTWARE', certs)
    files['t70/pe.cmd'] = crlf(HERE / 'guest/service.cmd')
    return names, files


def serviced(base, update, everything, work):
    """Overlay on the base image with the set's drivers added offline."""
    index = (update / 'Files.sha256').read_bytes() + (base / 'base.log').read_bytes() + (HERE / 'guest/service.cmd').read_bytes()
    name = f'{update.parent.name}-{"all" if everything else "boot"}-{hashlib.sha256(index).hexdigest()[:8]}'
    image = base / 'sets' / f'{name}.qcow2'
    if image.exists():
        return image
    image.parent.mkdir(exist_ok=True)
    folder = work / 'service'
    folder.mkdir()
    draft = folder / 'card.qcow2'
    t70vm.overlay(base / 'base.qcow2', draft)
    names, files = kit_payload(update, everything, folder)
    print(f'adding offline (WoaSetup.cmd /service-drivers): {", ".join(names)}', flush=True)
    card = t70vm.Card(draft, folder)
    card.write(files)
    vm = t70vm.virt(folder, [(draft, 'qcow2')], start=base / 'winpe.img')
    try:
        end = time.monotonic() + 900
        while vm.wait(5) and time.monotonic() < end:
            vm.shot(folder / 'screen.png')
    finally:
        vm.stop()
    logs = base / 'sets' / name
    card.read(logs)
    result = (logs / 'service.txt').read_text(errors='replace') if (logs / 'service.txt').exists() else ''
    if 'returned 0' not in result:
        sys.exit(f'the offline step failed; see {logs} and {folder}/screen.png\n{result[-1500:]}')
    card.write({})
    shutil.move(draft, image)
    shutil.rmtree(folder)
    return image


# ---- one start of the machine ---------------------------------------------
def board(a, folder, image, description):
    """The t70-test machine as board.json describes it (the firmware image as
    LK loads it, LK's device tree and tags), with the card behind MSDC1."""
    args = json.loads(description.read_text()) + [
        '-accel', a.accel, '-nodefaults', '-nic', 'none', '-no-shutdown', *a.board_arg,
        '-drive', f'if=none,id=sdmedium,format=qcow2,cache=unsafe,file={image}',
        '-device', 'sd-card,id=sd,drive=sdmedium,bus=sd-bus', '-serial', 'file:serial.log']
    return t70vm.Machine(folder, a.qemu, args)


def clock(vm):
    """KUSER_SHARED_DATA.InterruptTime: it runs while Windows lives, also when
    every processor idles with interrupts masked. None before the kernel."""
    found = re.search(r':\s*0x([0-9a-f]{16})', vm.monitor('x /1gx 0xfffff78000000008'))
    return int(found.group(1), 16) if found else None


def reports(vm):
    """What the machine says about itself: its options, and on the board the
    register pages no model answered ("unmodelled") and what the chip models
    counted and refused."""
    values = {}
    for p in vm.qmp('qom-list', path='/machine'):
        if p['type'] in ('string', 'bool') or p['type'].startswith(('int', 'uint')):
            try:
                value = values[p['name']] = vm.qmp('qom-get', path='/machine', property=p['name'])
            except RuntimeError:
                continue
            if isinstance(value, str) and '\n' in value:
                values[p['name']] = value.splitlines()
    return values


def nap(vm, seconds):
    """Press the power key as the owner does to send the tablet to sleep, and
    again after seconds to wake it."""
    try:
        for rest in (seconds, 0):
            vm.qmp('qom-set', path='/machine', property='power-key', value=True)
            vm.wait(0.5)
            vm.qmp('qom-set', path='/machine', property='power-key', value=False)
            print('  power key pressed', flush=True)
            vm.wait(rest)
    except RuntimeError as error:
        print(f'  this machine has no power key: {error}', flush=True)


def watch(vm, card, out, name, plan, limit):
    """Let Windows run until it powers off ('off'), its clock stands still for
    40 s or limit seconds pass; a Windows that did not power off leaves its
    memory in memory.elf. cpus.txt gets the clock and the program counters
    every 10 s, machine.json the reports of the machine at the end."""
    start, still, last, shown, picture, how = time.monotonic(), 0, None, None, None, None
    with open(out / name / 'cpus.txt', 'w') as trace:
        while not how and vm.wait(10):
            seconds = int(time.monotonic() - start)
            for at, event, data in vm.events:
                if event in ('RESET', 'SHUTDOWN', 'SUSPEND', 'WAKEUP', 'WATCHDOG'):
                    print(f'  {at:5.0f} s {event} {data.get("reason", data.get("action", ""))}', flush=True)
                if event == 'SHUTDOWN':
                    how = 'off'
            vm.events.clear()
            if how:
                break
            now = clock(vm)
            still = still + 1 if now and now == last else 0
            last = now
            pcs = re.findall(r'PC=([0-9a-f]+)', vm.monitor('info registers -a'))
            trace.write(f'{seconds} {now} {" ".join(pcs)}\n')
            trace.flush()
            shot = out / 'screens' / f'{name}-{seconds:05d}.png'
            if vm.shot(shot):
                if shot.read_bytes() == picture:
                    shot.unlink()
                else:
                    picture = shot.read_bytes()
            if seconds % 60 < 10:
                try:
                    done = card.read(out, vm, only={'agent.log'})
                except (SystemExit, ValueError, IndexError, struct.error):
                    done = shown
                if done and done != shown:
                    shown = done
                    print(f'  {seconds:5d} s step {done} of {len(plan)}: {plan[done - 1]}', flush=True)
                    if plan[done - 1].startswith('sleep '):
                        nap(vm, int(plan[done - 1].split()[1]))
                        last = None
            if still >= 4 or seconds > limit:
                vm.qmp('stop')
                vm.shot(out / 'screens' / f'{name}-end.png')
                vm.qmp('dump-guest-memory', paging=False, protocol=f'file:{out / name / "memory.elf"}')
                how = 'the clock of Windows stands still' if still >= 4 else f'no end after {limit} s'
    for at, event, data in vm.events:
        print(f'  {at:5.0f} s {event} {data.get("reason", "")}', flush=True)
    if vm.alive():
        (out / name / 'machine.json').write_text(json.dumps(reports(vm), indent=1) + '\n')
    return how or 'off'


def read_dump(a, dump, sets):
    """Bug check of a dump or memory image, read by verify/read-dump.py; its
    full text (every processor's stack) goes next to the dump."""
    if not a.symbols:
        return 'not read (no --symbols)'
    report = dump.with_suffix('.json')
    r = subprocess.run([sys.executable, '-I', HERE / 'verify/read-dump.py', dump, '--symbols', a.symbols, '--download', '--json', report,
                        *(x for update in sets for x in ('--set', update))], capture_output=True, text=True)
    dump.with_suffix('.txt').write_text(r.stdout + r.stderr)
    try:
        first = json.loads(report.read_text())[0]
    except (OSError, ValueError, IndexError):
        return f'not read, see {dump.with_suffix(".txt").name}'
    return f'{first["bugcheck"]} {first["name"]} ({", ".join(first["parameters"])})' if int(first['bugcheck'], 16) else 'no bug check'


def run_plan(a, card, plan, out, sets, start_machine, boards):
    """Start the machine until the plan is done or the same step has stopped
    Windows twice. Returns the stops and the number of steps begun."""
    stops, starts, done, stuck = [], 0, 0, 0
    while done < len(plan) and starts < a.starts and stuck < 2:
        starts += 1
        folder = out / f'start-{starts}'
        folder.mkdir()
        description = boards[min(starts, len(boards)) - 1]
        print(f'start {starts}' + (f' on {description}' if description else ''), flush=True)
        vm = start_machine(folder, description)
        try:
            how = watch(vm, card, out, folder.name, plan, a.minutes * 60)
        finally:
            vm.stop()
        before, done = done, card.read(out)
        if how != 'off':
            how += ': ' + read_dump(a, folder / 'memory.elf', sets)
        elif done == before:
            how = 'the machine went off without a step of the plan done'
        if how != 'off':
            stops.append(f'start {starts}, at "{plan[done - 1] if done else "the first start"}": {how}')
            print('  ' + stops[-1], flush=True)
        stuck = stuck + 1 if done == before else 0
    return stops, done


# ---- reading a run --------------------------------------------------------
def summary(out, sets, plan, done, stops):
    """summary.txt: one line per driver of the sets from the last device list
    of the plan, every other device with a problem, memory ranges two devices
    hold, and what stopped Windows."""
    lines, devices, packages, listed = [], [], [], set()
    for folder in [out / step.split()[1] for step in plan[:done] if step.startswith('collect ')][::-1]:
        if (folder / 'devices.json').exists() and (folder / 'packages.json').exists():
            devices = json.loads((folder / 'devices.json').read_text('utf-8-sig'))
            packages = json.loads((folder / 'packages.json').read_text('utf-8-sig'))
            lines.append(f'device list: {folder.name}')
            break
    for update in sets if lines else []:
        for inf in sorted(update.glob('Drivers/*/*.inf')):
            text = inf.read_bytes().decode('utf-16' if inf.read_bytes()[:2] in (b'\xff\xfe', b'\xfe\xff') else 'latin-1')
            version = next((l.split(',')[-1].split(';')[0].strip() for l in text.splitlines() if l.strip().lower().startswith('driverver')), '?')
            stored = [p for p in packages if p['Inf'].lower() == inf.name.lower()]
            same = [p for p in stored if p['Version'] == version]
            line = f'{update.parent.name} {inf.stem} {version}: ' + (
                f'installed ({same[0]["Published"]})' if same else
                f'NOT installed (store has {", ".join(p["Version"] for p in stored) or "nothing"})')
            names = {p['Published'].lower() for p in stored}
            bound = [d for d in devices if d['Present'] and (d['Inf'] or '').lower() in names]
            for d in bound:
                state = 'started' if d['Problem'] == 0 and d['Status'] == 'OK' else f'problem {d["Problem"]} status {d["ProblemStatus"]}'
                line += f' | {d["InstanceId"]} {d["AcpiPath"] or ""} {d["DriverVersion"]}: {state}'
                listed.add(d['InstanceId'])
            lines.append(line + ('' if bound else ' | no device runs on it'))
    if not lines:
        lines.append('no device list: Windows did not get as far as the first "collect" of the plan')
    lines += [f'problem {d["Problem"]} status {d["ProblemStatus"]}: {d["InstanceId"]} {d["AcpiPath"] or ""} ({d["Inf"] or "no driver"})'
              for d in devices if d['Present'] and d['Problem'] and d['InstanceId'] not in listed]
    widest = None
    for span in sorted((int(m[1], 16), int(m[2], 16), d['InstanceId']) for d in devices if d['Present']
                       for m in (re.match('mem 0x([0-9A-F]+)-0x([0-9A-F]+)$', r or '') for r in d['Resources']) if m):
        if widest and span[0] <= widest[1] and span[2] != widest[2]:
            lines.append(f'same memory: {widest[2]} {widest[0]:#x}-{widest[1]:#x} and {span[2]} {span[0]:#x}-{span[1]:#x}')
        widest = span if not widest or span[1] > widest[1] else widest
    lines += [f'stopped: {c}' for c in stops]
    lines.append(f'plan: {done} of {len(plan)} steps done' + ('' if done == len(plan) else f'; next would be "{plan[done]}"'))
    (out / 'summary.txt').write_text('\n'.join(lines) + '\n')
    print('\n'.join(lines))


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('--base', required=True, type=Path, help='folder of make-base.py')
    ap.add_argument('--set', required=True, type=Path, action='append', help='folder with WoaUpdate; repeat to install one set over the other')
    ap.add_argument('--out', required=True, type=Path, help='new folder for the results')
    ap.add_argument('--qemu', type=Path, help='QEMU with the t70-test board (Tests/Qemu/prepare-qemu.py)')
    ap.add_argument('--board', type=Path, action='append', default=[],
                    help='board.json of Tests/Qemu/virtual-tablet.py: firmware image and LK hand-off; '
                         'a second one is used from the second start of the machine on (the firmware flashed after the set went in)')
    ap.add_argument('--board-arg', action='append', default=[], help='one more argument for the board')
    ap.add_argument('--accel', default='hvf', help='tcg,thread=multi where HVF is missing (Linux)')
    ap.add_argument('--symbols', type=Path, help='symbol store of verify/read-dump.py, to name the bug check of a stop')
    ap.add_argument('--verifier', metavar='PROFILE', help='run the scenarios under Driver Verifier (verify/verifier.ps1: first, pool, lowres)')
    ap.add_argument('--acpi', action='store_true',
                    help='let Windows report its ACPI tables and devices before and after each set (verify/acpi-report.ps1)')
    ap.add_argument('--offline-all', action='store_true', help='add every package of the first set offline, as the kit does after Setup')
    ap.add_argument('--minutes', type=int, default=20, help='limit for one start of the machine')
    ap.add_argument('--starts', type=int, default=8, help='limit for starts of the machine')
    ap.add_argument('--memory-image', action='store_true', help='keep memory.elf of a stopped Windows also when it was read or left a dump')
    ap.add_argument('--keep-card', action='store_true', help='keep the card image of the run (card.qcow2)')
    ap.add_argument('--restarts', type=int, default=0, help='restart this many times more, with the device list after each')
    ap.add_argument('--cycle', action='store_true', help='disable and enable every device of the sets')
    ap.add_argument('--faststartup', action='store_true', help='shut down for a fast startup and start')
    ap.add_argument('--hibernate', action='store_true', help='hibernate and resume')
    ap.add_argument('--sleep', type=int, metavar='SECONDS', help='sleep (S0 idle) by the power key and wake by it after SECONDS')
    ap.add_argument('--remove', action='append', default=[], metavar='INF', help='remove this driver package, restart')
    ap.add_argument('--kernel-dump', action='store_true', help='kernel memory dumps instead of small ones')
    ap.add_argument('--crash', action='store_true', help='end with a deliberate stop (0xEF) to see a dump written and read')
    ap.add_argument('--step', action='append', default=[], help='one more line for the plan (guest/steps.ps1)')
    ap.add_argument('--stock-machine', action='store_true',
                    help='run the plan in the stock machine instead: a test of these tools, never a driver or ACPI result')
    a = ap.parse_args()
    if not a.stock_machine and not (a.qemu and a.board):
        ap.error('--qemu and --board are needed')
    out, base = a.out.resolve(), a.base.resolve()
    out.mkdir(parents=True)
    (out / 'screens').mkdir()
    sets = [s.resolve() / 'WoaUpdate' for s in a.set]

    plan = (['dump kernel'] if a.kernel_dump else []) + ['collect start'] + (['acpi start'] if a.acpi else [])
    for update in sets:
        plan += [f'install {update.parent.name}', 'restart', f'collect {update.parent.name}']
        plan += [f'acpi {update.parent.name}'] if a.acpi else []
    scenes = []
    for n in range(a.restarts):
        scenes += ['restart', f'collect restart-{n + 1}']
    scenes += ['cycle', 'collect cycle'] if a.cycle else []
    scenes += ['faststartup', 'collect faststartup'] if a.faststartup else []
    scenes += ['hibernate', 'collect hibernate'] if a.hibernate else []
    scenes += [f'sleep {a.sleep}', 'collect sleep'] if a.sleep else []
    for inf in a.remove:
        scenes += [f'remove {inf}', 'restart', f'collect remove-{Path(inf).stem}']
    scenes += a.step + (['crash'] if a.crash else ['shutdown'])
    if a.verifier:
        # Its counters live for one start: save them before each one ends.
        plan += [f'verifier arm {a.verifier}', 'restart', 'collect verifier']
        ends = [i for i, step in enumerate(scenes) if step in ('restart', 'shutdown', 'crash')]
        for n, i in reversed(list(enumerate(ends, 1))):
            scenes[i:i] = [f'verifier stats verifier-{n}'] + (['verifier disarm'] if i == ends[-1] else [])
    plan += scenes

    image = out / 'card.qcow2'
    t70vm.overlay(base / 'base.qcow2' if a.stock_machine else serviced(base, sets[0], a.offline_all, out), image)
    card = t70vm.Card(image, out)
    files = {'t70/run.cmd': crlf(HERE / 'guest/run.cmd'), 't70/steps.ps1': crlf(HERE / 'guest/steps.ps1'),
             't70/plan.txt': '\r\n'.join(plan).encode() + b'\r\n'}
    for update in sets:
        files.update(tree(update, f't70/sets/{update.parent.name}/WoaUpdate/'))
    files.update(tree(HERE / 'verify', 't70/verify/') if (HERE / 'verify').is_dir() else {})
    card.write(files)
    (out / 'plan.txt').write_text('\n'.join(plan) + '\n')
    print('plan: ' + '; '.join(plan), flush=True)

    if a.stock_machine:
        print('STOCK MACHINE: a test of these tools; nothing here says anything about the T70 drivers or tables', flush=True)
        stops, done = run_plan(a, card, plan, out, sets, lambda folder, description: t70vm.virt(folder, [(image, 'qcow2')]), [None])
    else:
        stops, done = run_plan(a, card, plan, out, sets, lambda folder, description: board(a, folder, image, description),
                               [b.resolve() for b in a.board])
    if stops:
        # Windows saves the dump of a stop at its next start: let a
        # copy-on-write child start in the stock machine and hand the dumps over.
        print('reading the dumps of the stopped Windows (stock machine)', flush=True)
        child, folder = out / 'after-stop.qcow2', out / 'after-stop'
        folder.mkdir()
        t70vm.overlay(image, child)
        after = t70vm.Card(child, out)
        after.write({**{k: v for k, v in files.items() if not k.startswith('t70/sets/')}, 't70/plan.txt': b'collect devices\r\nshutdown\r\n'})
        vm = t70vm.virt(folder, [(child, 'qcow2')])
        try:
            end = time.monotonic() + 900
            while vm.wait(10) and time.monotonic() < end:
                vm.shot(folder / 'screen.png')
        finally:
            vm.stop()
        after.read(folder)
        child.unlink()
        (out / 'Minidump').mkdir(exist_ok=True)
        dumps = [Path(shutil.copy2(d, out / 'Minidump')) for d in sorted((folder / 'Minidump').glob('*.dmp'))]
        for dump in dumps:
            stops.append(f'{dump.name}: {read_dump(a, dump, sets)}')
            print('  ' + stops[-1], flush=True)
        if not a.memory_image:
            for elf in out.glob('start-*/memory.elf'):
                if dumps or elf.with_suffix('.json').exists():
                    elf.unlink()
    for store in out.glob('*/vars.fd'):
        store.unlink()
    if not a.keep_card:
        image.unlink()
    summary(out, sets, plan, done, stops)
    sys.exit(1 if stops or done < len(plan) else 0)


if __name__ == '__main__':
    main()
