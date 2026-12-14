#!/usr/bin/env python3
# Test harness only (not part of the kit): run a stick image and a target
# disk in QEMU virt + AAVMF (no TPM, no Secure Boot) and take screenshots.
#   run-virt.py NAME STICK.img TARGET.img      env: MINUTES, EVERY, STICK_BOOT=1|0
import json, os, shutil, socket, subprocess, sys, time
from pathlib import Path

name, stick, target = sys.argv[1:4]
minutes = float(os.environ.get('MINUTES', '240'))
every = int(os.environ.get('EVERY', '60'))
base = Path(os.environ.get('BASE', '.')).resolve()
out = base / name
out.mkdir(parents=True, exist_ok=False)
vars_fd = Path(os.environ.get('VARS', str(base / 'vars.fd')))
if not vars_fd.exists():
    raise SystemExit('no vars')
qmp_path = out / 'qmp.sock'
stick_dev = 'usb-storage,drive=stick,removable=on' + (',bootindex=1' if os.environ.get('STICK_BOOT', '1') == '1' else '')
cmd = ['qemu-system-aarch64', '-M', 'virt,gic-version=3,acpi=on', *os.environ.get('ACCEL', '-accel hvf').split(),
       '-cpu', os.environ.get('CPU', 'host'), '-m', '6144', '-smp', '6', '-nodefaults', '-nic', 'none',
       '-display', 'none', '-rtc', 'base=localtime',
       '-device', 'ramfb', '-device', 'qemu-xhci', '-device', 'usb-kbd', '-device', 'usb-tablet',
       '-drive', 'if=pflash,unit=0,format=raw,readonly=on,file=' + os.environ.get('CODE', 'code.fd') + '',
       '-drive', f'if=pflash,unit=1,format=raw,file={vars_fd}',
       '-drive', f'if=none,format=raw,id=stick,file={stick}' + (',snapshot=on' if os.environ.get('SNAP_STICK') == '1' else ''), '-device', stick_dev,
       '-drive', f'if=none,format=raw,id=target,file={target}' + (',snapshot=on' if os.environ.get('SNAP_TARGET') == '1' else ''), '-device', 'nvme,drive=target,serial=WOATARGET',
       *os.environ.get('EXTRA', '').split(),
       '-serial', f'file:{out}/serial.log', '-qmp', f'unix:{qmp_path},server=on,wait=off', '-no-reboot']
log = open(out / 'qemu.log', 'w')
proc = subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT)
for _ in range(100):
    if qmp_path.exists():
        break
    time.sleep(0.1)
s = socket.socket(socket.AF_UNIX)
s.connect(str(qmp_path))
f = s.makefile('rw')
f.readline()

def qmp(cmd, **args):
    f.write(json.dumps({'execute': cmd, 'arguments': args}) + '\n')
    f.flush()
    while True:
        r = json.loads(f.readline())
        if 'return' in r or 'error' in r:
            return r

qmp('qmp_capabilities')
start = time.monotonic()
cmds = out / 'cmd'
cmds.touch()
done = 0
last = start
try:
    while proc.poll() is None and time.monotonic() - start < minutes * 60:
        time.sleep(1)
        t = int(time.monotonic() - start)
        lines = cmds.read_text().splitlines()
        shot = False
        for line in lines[done:]:
            op, _, arg = line.partition(' ')
            if op == 'key':
                for k in arg.split():
                    qmp('human-monitor-command', **{'command-line': f'sendkey {k}'})
                    time.sleep(0.3)
            elif op == 'shot':
                shot = True
            print(t, 'cmd', line, flush=True)
        done = len(lines)
        if shot or time.monotonic() - last >= every:
            last = time.monotonic()
            try:
                qmp('screendump', filename=str(out / f's{t:05d}.png'), format='png')
            except Exception as e:
                print('screendump failed', e, flush=True)
                break
            print(t, 'running' if proc.poll() is None else 'exited', flush=True)
finally:
    if proc.poll() is None:
        try:
            qmp('quit')
        except Exception:
            proc.terminate()
    proc.wait()
    print('qemu exited', proc.returncode, 'after', int(time.monotonic() - start), 's', flush=True)
