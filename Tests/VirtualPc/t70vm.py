# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host side of the virtual T70: FAT32 volumes, partitions inside qcow2
images and one QEMU machine driven through QMP."""
import itertools
import json
import os
import select
import shutil
import signal
import socket
import struct
import subprocess
import sys
import time
from array import array
from pathlib import Path

SECTOR = 512
RESERVED = 32
STAMP = (2026 - 1980) << 9 | 12 << 5 | 22
END = 0x0FFFFFFF


def _stopped(number, frame):
    sys.exit(f'stopped by signal {number}')


# A stopped script still ends its machine (the finally of its caller).
for _signal in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP, signal.SIGALRM):
    signal.signal(_signal, _stopped)


def run(*cmd, **kw):
    r = subprocess.run([str(c) for c in cmd], text=True, capture_output=True, **kw)
    if r.returncode:
        sys.exit(f'{cmd[0]} failed ({r.returncode}): {r.stderr.strip()[-800:]}')
    return r.stdout


# ---- FAT32 ----------------------------------------------------------------
def _entry(short, attr, cluster, size):
    return struct.pack('<11sBBBHHHHHHHI', short, attr, 0, 0, 0, STAMP, STAMP, cluster >> 16, 0, STAMP, cluster & 0xFFFF, size)


def _long(short, name):
    raw = name.encode('utf-16-le')
    units = [raw[i:i + 2] for i in range(0, len(raw), 2)]
    if len(units) % 13:
        units.append(b'\0\0')
    units += [b'\xff\xff'] * (-len(units) % 13)
    check = 0
    for b in short:
        check = ((check & 1) << 7) + (check >> 1) + b & 0xFF
    parts = [b''.join(units[i:i + 13]) for i in range(0, len(units), 13)]
    return b''.join(struct.pack('<B10sBBB12sH4s', n | (0x40 if n == len(parts) else 0), p[:10], 0x0F, 0, check, p[10:22], 0, p[22:])
                    for n, p in reversed(list(enumerate(parts, 1))))


def write_fat32(path, size, label, files, partition=0):
    """Create path with a FAT32 volume of size bytes holding files
    {'dir/name': bytes or Path}. With partition > 0 the volume is the one MBR
    partition of a disk and starts at that byte."""
    per = 8 if size <= 8 << 30 else 32
    total = size // SECTOR
    fat_len = -(-(total // per + 2) * 4 // SECTOR)
    data = RESERVED + 2 * fat_len
    count = (total - data) // per
    if count < 65525:
        raise ValueError('too small for FAT32')
    tree = {}
    for name, content in files.items():
        node = tree
        *folders, leaf = name.split('/')
        for d in folders:
            node = node.setdefault(d, {})
        node[leaf] = content
    fat = array('I', [0x0FFFFFF8, END])
    serial = itertools.count(1)

    with open(path, 'wb') as f:
        f.truncate(partition + size)

        def take(length):
            n = max(1, -(-length // (per * SECTOR)))
            start = len(fat)
            fat.extend(range(start + 1, start + n))
            fat.append(END)
            if len(fat) - 2 > count:
                raise ValueError(f'{path}: the files need more than {size >> 20} MiB')
            f.seek(partition + (data + (start - 2) * per) * SECTOR)
            return start

        def folder(node, parent):
            own = take(32 * (2 + sum(-(-len(n.encode('utf-16-le')) // 26) + 1 for n in node)))
            out = [_entry(label.upper().ljust(11).encode()[:11], 0x08, 0, 0)] if parent is None else [
                _entry(b'.'.ljust(11), 0x10, own, 0), _entry(b'..'.ljust(11), 0x10, 0 if parent == 2 else parent, 0)]
            for name, content in node.items():
                ext = ''.join(c for c in name.rpartition('.')[2].upper() if c.isascii() and c.isalnum())[:3] if '.' in name else ''
                short = f'T{next(serial):07d}{ext:3}'.encode()
                if isinstance(content, dict):
                    out += [_long(short, name), _entry(short, 0x10, folder(content, own), 0)]
                    continue
                length = len(content) if isinstance(content, bytes) else content.stat().st_size
                start = take(length) if length else 0
                if isinstance(content, bytes):
                    f.write(content)
                elif length:
                    with open(content, 'rb') as src:
                        shutil.copyfileobj(src, f, 8 << 20)
                out += [_long(short, name), _entry(short, 0x20, start, length)]
            f.seek(partition + (data + (own - 2) * per) * SECTOR)
            f.write(b''.join(out))
            return own

        folder(tree, None)
        boot = struct.pack('<3s8sHBHBHHBHHHIIIHHIHH12sBBBI11s8s', b'\xeb\x58\x90', b'MSDOS5.0', SECTOR, per, RESERVED, 2, 0, 0, 0xF8, 0,
                           63, 255, partition // SECTOR, total, fat_len, 0, 0, 2, 1, 6, b'', 0x80, 0, 0x29, 0x54373056,
                           label.upper().ljust(11).encode()[:11], b'FAT32   ').ljust(510, b'\0') + b'\x55\xaa'
        info = (struct.pack('<I480xIII', 0x41615252, 0x61417272, count - (len(fat) - 2), len(fat))).ljust(508, b'\0') + b'\0\0\x55\xaa'
        for at in (0, 6):
            f.seek(partition + at * SECTOR)
            f.write(boot + info)
        for copy in range(2):
            f.seek(partition + (RESERVED + copy * fat_len) * SECTOR)
            fat.tofile(f)
        if partition:
            f.seek(0)
            f.write(struct.pack('<446xB3sB3sII48xH', 0x80, b'\xfe\xff\xff', 0x0C, b'\xfe\xff\xff', partition // SECTOR, total, 0xAA55))


class Fat32:
    """Read the files of a FAT32 volume that starts at offset of an open file."""

    def __init__(self, f, offset=0):
        self.f = f
        f.seek(offset)
        boot = f.read(SECTOR)
        sector, per, reserved, fats = struct.unpack_from('<HBHB', boot, 11)
        length, = struct.unpack_from('<I', boot, 36)
        self.root, = struct.unpack_from('<I', boot, 44)
        if boot[510:] != b'\x55\xaa' or boot[82:87] != b'FAT32':
            raise ValueError('not a FAT32 volume')
        self.cluster = sector * per
        self.data = offset + (reserved + fats * length) * sector
        f.seek(offset + reserved * sector)
        self.fat = array('I')
        self.fat.frombytes(f.read(length * sector))

    def read(self, cluster, size=None):
        out = []
        while 2 <= cluster < 0x0FFFFFF8:
            self.f.seek(self.data + (cluster - 2) * self.cluster)
            out.append(self.f.read(self.cluster))
            cluster = self.fat[cluster] & END
        return b''.join(out)[:size]

    def walk(self, cluster=None, prefix=''):
        """(path, first cluster, size) of every file."""
        raw = self.read(cluster or self.root)
        long = []
        for i in range(0, len(raw), 32):
            e = raw[i:i + 32]
            if e[0] == 0:
                break
            if e[11] == 0x0F and e[0] != 0xE5:
                long.insert(0, e[1:11] + e[14:26] + e[28:32])
                continue
            name = b''.join(long).decode('utf-16-le', 'replace').split('\0')[0]
            long = []
            if e[0] in (0xE5, 0x2E) or e[11] & 0x08:
                continue
            if not name:
                base, ext = e[:8].decode('cp437').rstrip(), e[8:11].decode('cp437').rstrip()
                name = (base.lower() if e[12] & 0x08 else base) + ('.' + (ext.lower() if e[12] & 0x10 else ext) if ext else '')
            first = struct.unpack_from('<H', e, 20)[0] << 16 | struct.unpack_from('<H', e, 26)[0]
            if e[11] & 0x10:
                yield from self.walk(first, prefix + name + '/')
            else:
                yield prefix + name, first, struct.unpack_from('<I', e, 28)[0]

    def extract(self, folder, prefix='', only=None):
        """Copy the files below prefix (or just the names in only) into folder."""
        for name, first, size in self.walk():
            if name.lower().startswith(prefix.lower()) and (only is None or name[len(prefix):].lower() in only):
                target = Path(folder) / name[len(prefix):]
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(self.read(first, size))


# ---- partitions inside a qcow2 image --------------------------------------
def overlay(base, path):
    run('qemu-img', 'create', '-q', '-f', 'qcow2', '-F', 'qcow2', '-b', Path(base).resolve(), path)


def _region(image, offset, size):
    return {'driver': 'raw', 'offset': offset, 'size': size,
            'file': {'driver': 'qcow2', 'file': {'driver': 'file', 'filename': str(image)}}}


def read_region(image, offset, size, out, running=False):
    """Copy size bytes at offset of a qcow2 image into the raw file out
    (running: QEMU has the image open and is paused, see Machine.paused)."""
    run('qemu-img', 'convert', *(['-U'] if running else []), '-O', 'raw', 'json:' + json.dumps(_region(image, offset, size)), out)


def write_region(image, offset, raw):
    def flat(d, prefix=''):
        for k, v in d.items():
            yield from flat(v, prefix + k + '.') if isinstance(v, dict) else [f'{prefix}{k}={str(v).replace(",", ",,")}']
    run('qemu-img', 'convert', '-n', '-f', 'raw', raw, '--target-image-opts',
        ','.join(flat(_region(image, offset, Path(raw).stat().st_size))))


def partitions(image, work, running=False):
    """[(name, first byte, bytes)] of the GPT of a qcow2 image."""
    head = Path(work) / 'gpt.bin'
    read_region(image, 0, 1 << 20, head, running)
    raw = head.read_bytes()
    head.unlink()
    if raw[512:520] != b'EFI PART':
        raise ValueError(f'{image}: no GPT')
    at, count, each = struct.unpack_from('<Q', raw, 512 + 72)[0] * SECTOR, *struct.unpack_from('<II', raw, 512 + 80)
    out = []
    for i in range(count):
        e = raw[at + i * each:at + (i + 1) * each]
        first, last = struct.unpack_from('<QQ', e, 32)
        if any(e[:16]):
            out.append((e[56:128].decode('utf-16-le').rstrip('\0'), first * SECTOR, (last - first + 1) * SECTOR))
    return out


class Card:
    """A card image and its exchange volume, the last partition."""

    def __init__(self, image, work):
        self.image, self.work = Path(image), Path(work)
        _, self.offset, self.size = partitions(image, work)[-1]

    def write(self, files):
        raw = self.work / 'exchange.img'
        write_fat32(raw, self.size, 'T70X', files)
        write_region(self.image, self.offset, raw)
        raw.unlink()

    def read(self, folder, vm=None, only=None):
        """Copy \\t70\\out (or just the names in only) into folder; returns the
        number of plan steps begun. With vm the machine is running."""
        raw = self.work / 'exchange.img'
        try:
            if vm:
                with vm.paused():
                    read_region(self.image, self.offset, self.size, raw, running=True)
            else:
                read_region(self.image, self.offset, self.size, raw)
            with open(raw, 'rb') as f:
                volume = Fat32(f)
                volume.extract(folder, 't70/out/', only)
                state = [volume.read(first, size) for name, first, size in volume.walk() if name.lower() == 't70/state.txt']
            return int(state[0].split()[0]) if state and state[0].split() else 0
        finally:
            raw.unlink(missing_ok=True)


# ---- one QEMU machine -----------------------------------------------------
class Machine:
    """QEMU started headless in folder with a QMP socket there; its events
    are kept as (seconds since start, name, data)."""

    def __init__(self, folder, binary, args):
        self.dir = Path(folder)
        self.events, self.buffer, self.start = [], b'', time.monotonic()
        self.log = open(self.dir / 'qemu.log', 'a')
        (self.dir / 'qmp.sock').unlink(missing_ok=True)
        cmd = [str(binary), *map(str, args), '-display', 'none', '-qmp', 'unix:qmp.sock,server=on,wait=off']
        self.log.write(' '.join(cmd) + '\n')
        self.log.flush()
        self.proc = subprocess.Popen(cmd, stdout=self.log, stderr=self.log, stdin=subprocess.DEVNULL, cwd=self.dir)
        self.sock = socket.socket(socket.AF_UNIX)
        here = os.getcwd()
        os.chdir(self.dir)                      # a socket path holds 103 bytes: connect by its name
        try:
            for _ in range(200):
                try:
                    self.sock.connect('qmp.sock')
                    break
                except OSError:
                    if self.proc.poll() is not None:
                        sys.exit('QEMU did not start:\n' + (self.dir / 'qemu.log').read_text()[-2000:])
                    time.sleep(0.1)
            else:
                self.proc.kill()
                sys.exit('QEMU opened no QMP socket')
        finally:
            os.chdir(here)
        self.qmp('qmp_capabilities')

    def _pump(self, timeout):
        """Queue events; return the first command reply, or None after timeout."""
        end = time.monotonic() + timeout
        while True:
            line, sep, rest = self.buffer.partition(b'\n')
            if sep:
                self.buffer = rest
                msg = json.loads(line)
                if 'event' in msg:
                    self.events.append((round(time.monotonic() - self.start, 1), msg['event'], msg.get('data', {})))
                elif 'QMP' not in msg:
                    return msg
                continue
            left = end - time.monotonic()
            if left <= 0 or not select.select([self.sock], [], [], left)[0]:
                return None
            data = self.sock.recv(65536)
            if not data:
                raise ConnectionError('QEMU closed QMP')
            self.buffer += data

    def qmp(self, command, **arguments):
        self.sock.sendall(json.dumps({'execute': command, 'arguments': arguments}).encode() + b'\n')
        reply = self._pump(120)
        if reply is None or 'error' in reply:
            raise RuntimeError(f'{command}: {reply}')
        return reply['return']

    def monitor(self, line):
        return self.qmp('human-monitor-command', **{'command-line': line})

    def alive(self):
        return self.proc.poll() is None

    def wait(self, seconds):
        """Let the guest run for up to seconds; False once QEMU is gone."""
        try:
            self._pump(seconds)
        except (ConnectionError, OSError):
            self.proc.wait(30)
        return self.alive()

    def keys(self, *names):
        for name in names:
            self.qmp('send-key', keys=[{'type': 'qcode', 'data': k} for k in name.split('-')])

    def shot(self, path):
        """Screen as PNG; False when the machine has no picture to give."""
        try:
            self.qmp('screendump', filename=str(path), format='png')
        except RuntimeError:
            return False
        return True

    def paused(self):
        """Context: the guest stands still and QEMU has written its images out."""
        machine = self

        class Paused:
            def __enter__(self):
                machine.qmp('stop')

            def __exit__(self, *exc):
                if machine.alive():
                    machine.qmp('cont')
        return Paused()

    def stop(self):
        if self.alive():
            try:
                self.qmp('quit')
            except (RuntimeError, ConnectionError, OSError):
                self.proc.terminate()
        try:
            self.proc.wait(30)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
        self.sock.close()
        self.log.close()
        (self.dir / 'qmp.sock').unlink(missing_ok=True)


def virt(folder, disks, start=None):
    """Windows in stock QEMU 'virt' with HVF, used only to install Windows and
    to service or read an image: disks are (file, format) in disk order on
    one NVMe controller and the firmware starts the first that has a loader,
    or the read-only raw disk start."""
    share = Path(shutil.which('qemu-system-aarch64')).resolve().parent.parent / 'share/qemu'
    variables = Path(folder) / 'vars.fd'
    if not variables.exists():
        shutil.copyfile(share / 'edk2-arm-vars.fd', variables)
    args = ['-M', 'virt,gic-version=3,highmem-mmio=off', '-accel', 'hvf', '-cpu', 'host', '-smp', '4', '-m', '4096',
            '-nodefaults', '-nic', 'none',
            '-device', 'ramfb', '-device', 'qemu-xhci', '-device', 'usb-kbd', '-device', 'usb-tablet',
            '-drive', f'if=pflash,unit=0,format=raw,readonly=on,file={share / "edk2-aarch64-code.fd"}',
            '-drive', f'if=pflash,unit=1,format=raw,file={variables}',
            '-device', 'nvme,id=nvme,serial=T70VIRT', '-serial', 'file:serial.log']
    for n, (file, fmt) in enumerate(disks, 1):
        args += ['-drive', f'if=none,id=d{n},format={fmt},cache=unsafe,discard=unmap,file={file}',
                 '-device', f'nvme-ns,drive=d{n},bus=nvme,nsid={n}']
    if start:
        args += ['-drive', f'if=none,id=start,format=raw,readonly=on,file={start}', '-device', 'nvme,drive=start,serial=T70START,bootindex=1']
    return Machine(folder, 'qemu-system-aarch64', args)
