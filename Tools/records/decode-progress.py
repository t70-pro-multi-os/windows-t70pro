#!/usr/bin/env python3
"""Print WOA-progress.txt with each MtkUfs and MtkSd REG_BINARY record decoded
   in place; a record repeated by a later step shows only its new events, and
   MtkIo (UFS link and I/O) and MtkSdIo (SD transfers) the change since the
   previous one.
   decode-progress.py WOA-progress.txt [MtkUfs Driver.c [MtkSd Driver.c]]"""
import re, struct, sys
from pathlib import Path

raw = Path(sys.argv[1]).read_bytes()
for enc in ('utf-8', 'cp949', 'latin-1'):
    try:
        text = raw.decode(enc)
        break
    except UnicodeDecodeError:
        pass
src = Path(sys.argv[2]).read_text().splitlines() if len(sys.argv) > 2 else []
sd_src = Path(sys.argv[3]).read_text().splitlines() if len(sys.argv) > 3 else []
ufs_stages = ['Stopped', 'Starting', 'Nop', 'Capacity', 'Ready']
sd_flags = ['HostReady', 'Settled', 'Faulted', 'ClockOpen', 'Removed', 'Removing']
sd_note_names = {
    0x19: 'SetBusWidth SDC_STS',
    0x1a: 'SetBusWidth SDC_CFG',
    0x53510002: 'SDC_STS after command engine refusal',
}
sd_busy_reasons = ('bus operation', 'active request', 'command engine', 'command reset needed')
sd_recovery_steps = {1: 'started', 2: 'sent again', 3: 'ended without a good transfer',
                     4: 'MSDC1 did not come out of reset (Faulted)', 5: 'DMA STOP did not finish after reset'}


def find_adapter(b):
    v, reason = struct.unpack_from('<II', b, 0)
    out = f'FindAdapter v{v} reason {reason}'
    if v >= 2 and len(b) >= 104:
        h = struct.unpack_from('<4I', b, 64)
        hce, hcs, is_, ahit, utrl, ms = struct.unpack_from('<6I', b, 80)
        out += (f' handoff {[hex(x) for x in h]} HCE {hce:#x} HCS {hcs:#x} IS {is_:#x}'
                f' AHIT {ahit:#x} UTRLBA {utrl:#x} at {ms} ms')
    return out


def init(b, last):
    ver, count, writes, busy, nodev, _ = struct.unpack_from('<6I', b, 0)
    r = struct.unpack_from('<20I', b, 24)
    out = [f'MtkInit v{ver} events {count} writes {writes} busy {busy} nodevice {nodev}'
           f' | HCS {r[5]:#x} HCE {r[6]:#x} IS {r[3]:#x} UTRLDBR {r[14]:#x}']
    for i in range(max(last, count - 16), count):
        line, stage, status, value, ms = struct.unpack_from('<HBBII', b, 104 + (i % 16) * 12)
        code = src[line - 1].strip() if 0 < line <= len(src) else ''
        st = ufs_stages[stage] if stage < len(ufs_stages) else stage
        out.append(f'    #{i:3d} {ms:>8} ms line {line:5d} {st:8} status {status:3d} value {value:#010x}  {code[:90]}')
    return out, count


def slot(b, last):
    # MtkSd SD_RECORD: Version, Count, Writes, Routine (successful block I/O,
    # CMD12 and CMD13), then a ring of 32 notes of 16 bytes.
    ver, count, writes, routine = struct.unpack_from('<IiII', b, 0)
    out = [f'MtkSlot v{ver} events {count} writes {writes} routine {routine}']
    for i in range(max(last, count - 32, 0), count):
        line, present, fl, status, value, ms = struct.unpack_from('<HBBIII', b, 16 + (i % 32) * 16)
        f = ','.join(n for k, n in enumerate(sd_flags) if fl & (1 << k))
        code = sd_src[line - 1].strip() if 0 < line <= len(sd_src) else ''
        if status in sd_note_names:
            code = f'{sd_note_names[status]} {code}'.rstrip()
        if status == 0x53510001:
            cause = ', '.join(name for bit, name in enumerate(sd_busy_reasons) if value & (1 << bit))
            code = f'Request busy: {cause}'
        if status == 0x53510003:
            code = f'Waiting for MSDC command bus: CMD{value}'
        # MtkSd 0.2.15.5 notes carry their code in value, the status beside it.
        if value & 0xFFFF0000 == 0x53520000:
            step = sd_recovery_steps.get(value & 0xF, f'step {value & 0xF}')
            code = (f'Block recovery CMD{(value >> 8) & 0xFF} resent {(value >> 4) & 0xF}x: {step}'
                    f' (error {status:#010x})')
        elif value & 0xFFFFFF00 == 0x53438000:
            sdcd = 'no answer' if status == 0xFFFFFFFF else status
            code = f'Card detect glitch ignored after {value & 0xFF} SDCD reads (last {sdcd})'
        elif value == 0x535800FD:
            code = 'Card may still be programming. Power cycle and card reset withheld.'
        elif value == 0x53490001:
            code = f'Interrupt claimed with MSDC_INTEN unreadable ({status} so far)'
        out.append(f'    #{i:3d} {ms:>9} ms line {line:5d} present {present} status {status:#010x}'
                   f' value {value:#010x} [{f}] {code[:80]}')
    return out, count


modes = {1: 'FAST', 2: 'SLOW', 4: 'FASTAUTO', 5: 'SLOWAUTO', 7: 'UNCHANGED'}


def io(b, last):
    # MtkUfs UFS_IO_RECORD v1: Version, LinkRead, Link[9], DirectReads,
    # DirectWrites, CopyReads, CopyWrites, Other, Errors, ByInterrupt, ByTimer,
    # MaxUs, MaxOpcode, Ms, Writes, Reserved, ReadBytes, WriteBytes, BusyUs.
    v = struct.unpack_from('<11I13I3Q', b, 0)
    link, read = v[2:11], v[1]
    (dr, dw, cr, cw, other, err, irq, tmr, maxus, maxop, ms, writes) = v[11:23]
    rb, wb, busy = v[24:27]
    out = []
    if read == 0x1ff:
        pm = link[0]
        out.append(f'MtkIo link RX {modes.get(pm >> 4, pm >> 4)} TX {modes.get(pm & 15, pm & 15)} '
                   f'gear RX {link[1]} TX {link[2]} series {"AB"[link[3] - 1] if link[3] in (1, 2) else link[3]} '
                   f'lanes RX {link[4]}/{link[6]} TX {link[5]}/{link[7]} max RX gear {link[8]}')
    else:
        out.append(f'MtkIo link read mask {read:#x} values {[hex(x) for x in link]}')
    n = dr + dw + cr + cw + other
    line = (f'    at {ms} ms (write {writes}): requests {n} (direct R{dr}/W{dw}, copy R{cr}/W{cw}, other {other}, '
            f'errors {err}), by interrupt {irq}, by timer {tmr}; read {rb / 1048576:.1f} MiB, written {wb / 1048576:.1f} MiB, '
            f'busy {busy / 1e6:.2f} s, longest {maxus} us (opcode {maxop:#04x})')
    out.append(line)
    if last:
        dt = (ms - last[0]) / 1000 if ms > last[0] else 0
        dn = n - last[1]
        dbytes = rb + wb - last[2]
        dbusy = (busy - last[3]) / 1e6
        if dt > 0:
            out.append(f'    since previous: {dt:.1f} s, {dn} requests, {dbytes / 1048576:.1f} MiB '
                       f'({dbytes / 1048576 / dt:.1f} MiB/s wall), busy {dbusy:.2f} s'
                       + (f' ({dbytes / 1048576 / dbusy:.1f} MiB/s busy)' if dbusy > 0 else ''))
    return out, (ms, n, rb + wb, busy)


def sd_write_timing(label, timing):
    (completed_ms, total_us, blocks, command, source, first_us, checks,
     last_pending_us, max_gap_us, service_us, stop_us) = timing
    how = {1: 'IRQ', 2: 'poll'}.get(source)
    if not how:
        return []
    pending = f'+{last_pending_us} us' if checks else 'not observed'
    block_unit = 'block' if blocks == 1 else 'blocks'
    check_unit = 'check' if checks == 1 else 'checks'
    return [
        f'    {label}: CMD{command}, {blocks} {block_unit}, {total_us} us total, '
        f'completed at {completed_ms} ms since boot',
        f'      from DMA start: first XFER_COMPL by {how} +{first_us} us, '
        f'last pending {pending} ({checks} pending {check_unit}), max check gap {max_gap_us} us',
        f'      first observation to DPC service {service_us} us, service through DMA STOP {stop_us} us',
    ]


def sd_io(b, last):
    # v1: 72-byte prefix; v2 adds interrupt and poll counters (80 bytes).
    # v3 keeps that prefix and extends it to 200 bytes; v4 appends 8 ULONGs.
    # v5 appends two 44-byte write observations after the entire v4 record.
    ver = struct.unpack_from('<I', b, 0)[0] if len(b) >= 4 else 0
    sizes = {1: 72, 2: 80, 3: 200, 4: 232, 5: 320}
    required = sizes.get(ver)
    if required is None:
        return ['MtkSdIo unsupported version {}'.format(ver)], last
    if len(b) < required:
        return ['MtkSdIo version {} truncated ({} of {} bytes)'.format(ver, len(b), required)], last
    irqs = polls = None
    if ver == 1:
        (ver, writes, ms, rc, wc, rb, wb, err, rounds, passes, maxus, maxidx, khz, width,
         rus, wus) = struct.unpack_from('<14I2Q', b, 0)
    else:
        (ver, writes, ms, rc, wc, rb, wb, err, rounds, passes, maxus, maxidx, khz, width,
         irqs, polls, rus, wus) = struct.unpack_from('<16I2Q', b, 0)
    out = ['MtkSdIo saved snapshot at {} ms (write {}): card {} kHz, {}-bit; reads {} '
           '({:.1f} MiB, {:.2f} s), writes {} ({:.1f} MiB, {:.2f} s), errors {}, '
           'block hand-overs {}, slot passes {}, longest {:.2f} ms (opcode {}){}'.format(
               ms, writes, khz, width, rc, rb * 512 / 1048576, rus / 1e6, wc,
               wb * 512 / 1048576, wus / 1e6, err, rounds, passes, maxus / 1000, maxidx,
               ', interrupts {}, poll wakes {}'.format(irqs, polls) if irqs is not None else '')]
    averages = []
    if rc:
        averages.append('read {:.2f} ms/command'.format(rus / rc / 1000))
    if wc:
        averages.append('write {:.2f} ms/command'.format(wus / wc / 1000))
    if averages:
        out.append('    saved cumulative averages: ' + ', '.join(averages))
    if ver >= 3:
        extra = struct.unpack_from('<30I', b, 80)
        if extra[0]:
            out.append('    longest SD request {} ms (command {}, completed at {} ms since boot); '
                       'longest bus operation {} ms'.format(extra[0], extra[1], extra[2], extra[6]))
    if ver >= 4:
        slow, write_us, write_blocks, setup_us, dma_us, stop_us, busy_us, split_stops = struct.unpack_from('<8I', b, 200)
        out.append('    writes taking at least 1 s: {}'.format(slow))
        if write_us:
            out.append('    longest successful unretried write: {:.2f} ms ({} blocks); '
                       'same-write stages: setup {:.2f} ms, data transfer {:.2f} ms, '
                       'extra auto-stop wait {:.2f} ms, observed card-busy wait {:.2f} ms'.format(
                           write_us / 1000, write_blocks, setup_us / 1000, dma_us / 1000,
                           stop_us / 1000, busy_us / 1000))
        out.append('    delayed auto-stop completions after transfer (reads/writes): {}'.format(split_stops))
    if ver == 5:
        peak = struct.unpack_from('<11I', b, 232)
        recent = struct.unpack_from('<11I', b, 276)
        if peak == recent:
            out.extend(sd_write_timing('peak and latest slow write', peak))
        else:
            out.extend(sd_write_timing('peak write', peak))
            out.extend(sd_write_timing('latest slow write', recent))
    if last and ms > last[0] and rb + wb >= last[1] and rus + wus >= last[2]:
        dt = (ms - last[0]) / 1000
        dbytes = (rb + wb - last[1]) * 512
        dbusy = (rus + wus - last[2]) / 1e6
        out.append('    since previous saved snapshot: {:.1f} s, {:.1f} MiB ({:.1f} MiB/s wall)'.format(
            dt, dbytes / 1048576, dbytes / 1048576 / dt) +
                   (', busy {:.2f} s ({:.1f} MiB/s busy)'.format(
                       dbusy, dbytes / 1048576 / dbusy) if dbusy > 0 else ''))
    return out, (ms, rb + wb, rus + wus)

seen = sd_seen = 0
io_last = sd_io_last = None
for line in text.splitlines():
    # The USB file appends runs. Their counters and clocks are independent.
    if re.fullmatch(r'\[[^]]+\] Setup returned -?[0-9]+', line):
        seen = sd_seen = 0
        io_last = sd_io_last = None
    mark = re.search(r'^\s*(MtkSdEntry|MtkSdSlots|MtkSlotInit)\s+REG_DWORD\s+(0x[0-9A-Fa-f]+)\s*$', line)
    if mark:
        name, raw_value = mark.groups()
        value = int(raw_value, 16)
        if name != 'MtkSlotInit':
            phase = 'DriverEntry' if name == 'MtkSdEntry' else 'GetSlotCount'
            print(f'  {name}: {phase} at {value} ms since boot')
        else:
            sd_init_stages = {
                1: 'crash dump mode refused',
                2: 'unexpected controller address',
                3: 'controller registers not mapped',
                4: 'unexpected register range length',
                5: 'device object unavailable',
                6: 'ACPI device unavailable',
                7: 'non-ACPI bus refused',
                0x80: 'SlotInitialize entered',
                0x81: 'reading card detect',
                0x100: 'initialized, card absent',
                0x101: 'initialized, card present',
            }
            print(f'  {name}={value:#x}: {sd_init_stages.get(value, "encoded initialization result")}')
        continue
    m = re.search(r'(MtkFindAdapter|MtkInit|MtkSlot|MtkSdIo|MtkIo)\s+REG_BINARY\s+([0-9A-Fa-f]+)', line)
    if not m:
        if line.strip():
            print(line.rstrip())
        continue
    b = bytes.fromhex(m.group(2))
    if m.group(1) == 'MtkFindAdapter':
        print('  ' + find_adapter(b))
    elif m.group(1) == 'MtkInit':
        lines, seen = init(b, seen)
        print('  ' + '\n'.join(lines))
    elif m.group(1) == 'MtkIo':
        lines, io_last = io(b, io_last)
        print('  ' + '\n'.join(lines))
    elif m.group(1) == 'MtkSdIo':
        lines, sd_io_last = sd_io(b, sd_io_last)
        print('  ' + '\n'.join(lines))
    else:
        lines, sd_seen = slot(b, sd_seen)
        print('  ' + '\n'.join(lines))
