#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Read Windows ARM64 crash dumps without WinDbg.

Prints the bug check with its parameters, the registers and the unwound stack of the crashing
thread, and module+offset as function and source line.

  read-dump.py DUMP... --symbols DIR [--set WOAUPDATE]... [--download] [--scan] [--json FILE]

DUMP        Windows\\Minidump\\*.dmp, a kernel or complete MEMORY.DMP, or the ELF memory image
            QEMU wrote with dump-guest-memory while Windows stood still (a stop it could not
            write down, or a hang); the last two show every processor and the device tree
--symbols   symbol store: <file>/<TimeDateStamp><SizeOfImage>/ holds an image and, for our own
            drivers, the .pdb or .map of its build (set-symbols.py fills it); Microsoft's images
            and PDBs lie in it as on their symbol server
--set       a driver set (WoaUpdate folder): its images are used directly and every loaded
            driver is checked against it by time stamp, size and checksum
--download  fetch missing Microsoft images and PDBs from msdl.microsoft.com into the store
--scan      also list every code address found in the stack memory (as WinDbg's dps)
"""
import argparse
import bisect
import json
import struct
import sys
import urllib.request
from datetime import datetime, timedelta, timezone
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import windump                                      # noqa: E402
from winpdb import Pdb                              # noqa: E402
from winpe import Image, Unwinder, canonical        # noqa: E402

SERVER = 'https://msdl.microsoft.com/download/symbols'
# KTRAP_FRAME members used here, for when the kernel's PDB is missing (26100 ARM64).
TRAP_FRAME = {'Sp': 0x98, 'Lr': 0x138, 'Fp': 0x140, 'Pc': 0x148, 'ExceptionActive': 0x0, 'FaultAddress': 0x8, 'Esr': 0x94}
# ESR_EL1: exception class (bits 31:26) and, for aborts, the fault status (bits 5:0)
CLASSES = {0x00: 'unknown instruction', 0x0e: 'illegal execution state', 0x15: 'system call', 0x20: 'instruction abort in user mode',
           0x21: 'instruction abort', 0x22: 'misaligned PC', 0x24: 'data abort in user mode', 0x25: 'data abort', 0x26: 'misaligned SP',
           0x3c: 'BRK instruction'}
FAULTS = {0: 'address size fault', 1: 'translation fault', 2: 'access flag fault', 3: 'permission fault'}
BREAKS = {0xf000: 'breakpoint', 0xf001: 'assertion', 0xf002: 'debug service', 0xf003: 'fast fail (code in x0)', 0xf004: 'division by zero'}


class Entry:
    """What is known about one loaded module."""

    def __init__(self):
        self.image = self.pdb = self.path = self.origin = None
        self.names, self.starts = [], []

    def name(self, rva):
        """(symbol, offset in it, start of the function) or None."""
        i = bisect.bisect_right(self.starts, rva) - 1
        if i < 0:
            return None
        start, name, length = self.names[i]
        return (name, rva - start, start) if not length or rva < start + length else None


class Symbols:
    def __init__(self, store, sets, download):
        self.store, self.download, self.entries, self.missing = store, download, {}, []
        self.sets = {}
        for folder in sets:
            for path in sorted(Path(folder).rglob('*')):
                if path.suffix.lower() in ('.sys', '.dll', '.exe') and path.is_file():
                    image = Image.file(path)
                    self.sets.setdefault(path.name.lower(), []).append((image, path))

    def _fetch(self, relative):
        path = self.store / relative if self.store else None
        if path and not path.is_file() and self.download:
            request = urllib.request.Request(f'{SERVER}/{relative}', headers={'User-Agent': 'Microsoft-Symbol-Server/10.0.0.0'})
            try:
                with urllib.request.urlopen(request, timeout=120) as reply:
                    data = reply.read()
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(data)
            except OSError as error:
                self.missing.append(f'{relative}: {error}')
        return path if path and path.is_file() else None

    def entry(self, module):
        key = (module.name.lower(), module.timestamp, module.size)
        if key in self.entries:
            return self.entries[key]
        entry = self.entries[key] = Entry()
        name = module.name
        candidates = self.sets.get(name.lower(), []) or self.sets.get(name.lower().removeprefix('dump_'), [])
        if candidates:
            same = [c for c in candidates if (c[0].timestamp, c[0].size) == (module.timestamp, module.size)]
            entry.origin = f'set file {same[0][1]}' if same else \
                f'NOT the set file {candidates[0][1]} (time stamp {candidates[0][0].timestamp:08x})'
            if same:
                entry.image, entry.path = same[0]
                name = same[0][1].name
        folder = f'{name}/{module.timestamp:08X}{module.size:x}'
        if entry.image is None and module.mapped:           # the image as the dump holds it
            try:
                entry.image = Image(module.mapped, module.name)
            except (ValueError, struct.error):
                pass
        if entry.image is None:
            path = self._fetch(f'{folder}/{name}')
            if path:
                entry.image, entry.path = Image.file(path), path
        local = sorted((self.store / folder).glob('*')) if self.store and (self.store / folder).is_dir() else []
        pdb = next((p for p in local if p.suffix.lower() == '.pdb'), None)
        record = entry.image.codeview() if entry.image else None
        if pdb is None and record:
            pdb = self._fetch(f'{record[0]}/{record[1]}/{record[0]}')
        if pdb:
            entry.pdb = Pdb(pdb, [s[1] for s in entry.image.sections] if pdb in local and entry.image else None)
            entry.names = entry.pdb.names()
        else:
            for path in (p for p in local if p.suffix.lower() == '.map'):
                entry.names = windump.linker_map(path)
        if entry.image is None:
            self.missing.append(f'{folder}/{name}: no image, frames in it are followed by the frame chain only')
        elif not entry.names:
            self.missing.append(f'{folder}: no .pdb or .map, functions of {name} have no names')
        entry.starts = [n[0] for n in entry.names]
        return entry


class Reader:
    def __init__(self, dump, symbols):
        self.dump, self.symbols = dump, symbols
        kernel = next((m for m in dump.modules if m.name.lower() == 'ntoskrnl.exe'), None)
        self.nt = symbols.entry(kernel).pdb if kernel else None
        dump.complete(self.nt)
        trap = self.nt.fields('_KTRAP_FRAME') if self.nt else {}
        self.trap = {k: trap[k][0] for k in TRAP_FRAME} if all(k in trap for k in TRAP_FRAME) else None

    def where(self, address, call=False):
        """Text for a code address. call: address is a return address, the line is the call's."""
        module = self.dump.module(address)
        if module is None:
            gone = next((u for u in self.dump.unloaded if u[1] <= address < u[2]), None)
            return f'<unloaded {gone[0]}>+{address - gone[1]:#x}' if gone else f'{address:#018x}'
        entry, rva = self.symbols.entry(module), address - module.base
        short = module.name.rsplit('.', 1)[0]
        found = entry.name(rva)
        if found:
            line = entry.pdb.line(rva - (4 if call else 0), found[2]) if entry.pdb else None
            return f'{short}!{windump.plain(found[0])}+{found[1]:#x}' + (f' [{line[0]}:{line[1]}]' if line else '')
        function = entry.image.function(rva - (4 if call else 0)) if entry.image else None
        return f'{short}+{rva:#x}' + (f' (function at +{function[0]:#x})' if function else '')

    def exception(self, frame):
        """What a trap frame says about the exception that made it: ', data abort, write, ...' or ''."""
        offsets = self.trap or TRAP_FRAME
        raw = self.dump.read(frame + offsets['Esr'], 4), self.dump.read(frame + offsets['FaultAddress'], 8)
        if not raw[0] or not raw[1] or self.dump.read(frame + offsets['ExceptionActive'], 1) != b'\1':   # 0 interrupt, 1 exception, 2 system call
            return ''
        esr, address = struct.unpack('<I', raw[0])[0], struct.unpack('<Q', raw[1])[0]
        kind = esr >> 26
        if kind in (0x20, 0x21, 0x24, 0x25):
            status = esr & 0x3f
            what = 'alignment fault' if status == 0x21 else f'{FAULTS.get(status >> 2, f"fault status {status:#x}")} level {status & 3}'
            return f', {CLASSES[kind]}{(", write" if esr & 0x40 else ", read") if kind & 4 else ""}, {what} at {address:#x} (ESR {esr:#x})'
        if kind == 0x3c:
            return f', BRK {esr & 0xffff:#x} {BREAKS.get(esr & 0xffff, "")} (ESR {esr:#x})'
        return f', {CLASSES[kind]} (ESR {esr:#x})' if kind in CLASSES and kind != 0x15 and esr else ''

    def stack(self, regs):
        """[(sp, pc, text, note)] from the given registers to the end of the readable stack."""
        unwinder = Unwinder(self.dump.read, self.trap or TRAP_FRAME)
        frames, call, note = [], False, ''
        for _ in range(256):
            pc, sp = regs['pc'], regs['sp']
            frames.append((sp, pc, self.where(pc, call), note))
            module = self.dump.module(pc)
            if module is None:
                break
            try:
                regs, how = unwinder.step(self.symbols.entry(module).image, pc - module.base, regs)
            except LookupError as error:
                frames.append((None, None, f'stopped: {error}', ''))
                break
            call = how != 'trap frame'
            note = {'trap frame': f'interrupted here (trap frame {regs.get("trap", 0):#x}{self.exception(regs.get("trap", 0))})',
                    'frame chain': 'by frame chain', 'leaf': ''}.get(how, '')
            if not regs['pc'] or (regs['pc'], regs['sp']) == (pc, sp):
                break
        return frames

    def scan(self):
        """Every code address in the saved stack memory: (stack address, value, text)."""
        out = []
        for base, data in self.dump.stack_memory():
            for o in range(0, len(data) - 7, 8):
                value = canonical(struct.unpack_from('<Q', data, o)[0])
                if self.dump.module(value) or any(u[1] <= value < u[2] for u in self.dump.unloaded):
                    out.append((base + o, value, self.where(value, True)))
        return out


def report(dump, symbols, scan):
    """The analysis of one dump as a dictionary."""
    reader = Reader(dump, symbols)
    code, parameters = dump.bugcheck
    name, meanings = windump.BUGCHECKS.get(code, ('', ()))
    out = {'file': str(dump.path), 'kind': dump.kind, 'bugcheck': f'{code:#x}', 'name': name,
           'parameters': [f'{p:#x}' for p in parameters],
           'parameter_notes': [f'P{i + 1} {p:#x}: {text}' + (f' = {reader.where(p)}' if dump.module(p) else '')
                               for i, (p, text) in enumerate(zip(parameters, meanings)) if text],
           'build': dump.build, 'processors': dump.processors}
    if dump.time:
        out['time'] = (datetime(1601, 1, 1, tzinfo=timezone.utc) + timedelta(microseconds=dump.time // 10)).isoformat()
        out['uptime_s'] = round(dump.uptime / 1e7, 1)
    out['process'] = dump.process(reader.nt)
    out['threads'] = []
    for title, regs in dump.contexts(reader.nt):
        frames = reader.stack(dict(regs))
        out['threads'].append({'title': title, 'registers': {k: f'{v:#x}' for k, v in regs.items()},
                               'stack': [{'sp': f'{sp:#x}' if sp is not None else '', 'pc': f'{pc:#x}' if pc is not None else '',
                                          'where': text, 'note': note} for sp, pc, text, note in frames]})
    if scan or any(t['stack'] and t['stack'][-1]['where'].startswith('stopped') for t in out['threads']):
        out['scan'] = [{'at': f'{a:#x}', 'value': f'{v:#x}', 'where': text} for a, v, text in reader.scan()]
    out['set'] = sorted(f'{m.name} {m.timestamp:08x}: {symbols.entry(m).origin}' for m in dump.modules
                        if m.name.lower() in symbols.sets or m.name.lower().removeprefix('dump_') in symbols.sets)
    out['unloaded'] = [f'{n} {a:#x}-{b:#x}' for n, a, b in dump.unloaded]
    out['devices'] = [{'depth': depth, 'path': path, 'service': service, 'state': state, 'problem': problem, 'status': f'{status:#x}'}
                      for depth, path, service, state, problem, status in dump.devices()]
    out['notes'] = ([] if reader.trap or not dump.modules else ['KTRAP_FRAME layout: built-in 26100 values, the kernel PDB is missing']) \
        + dump.notes + sorted(set(symbols.missing))
    return out


def show(r):
    print(f'== {r["file"]} ({r["kind"]}, Windows build {r["build"]}, {r["processors"]} processors)')
    if 'time' in r:
        print(f'crash time {r["time"]}, up {r["uptime_s"]} s')
    print(f'BUG CHECK {r["bugcheck"]} {r["name"]} ({", ".join(r["parameters"])})' if int(r['bugcheck'], 16) else
          'NO BUG CHECK: Windows stood still without one (the processors below show where)')
    for line in r['parameter_notes']:
        print('  ' + line)
    if r['process']:
        print('process ' + r['process'])
    for thread in r['threads']:
        print(f'\n{thread["title"]}')
        regs = list(thread['registers'].items())
        for i in range(0, len(regs), 4):
            print('  ' + '  '.join(f'{k:>4}={v[2:]:>016}' for k, v in regs[i:i + 4]))
        print('  # stack pointer    code address      function [source:line]')
        for i, f in enumerate(thread['stack']):
            print(f'  {i:2} {f["sp"][2:]:>016} {f["pc"][2:]:>016}  {f["where"]}' + (f'   <- {f["note"]}' if f['note'] else ''))
    if 'scan' in r:
        print('\ncode addresses in the stack memory (not all are calls)')
        for s in r['scan']:
            print(f'  {s["at"][2:]:>016} {s["value"][2:]:>016}  {s["where"]}')
    if r['devices']:
        print('\ndevice tree (service, state; a problem with its code and status)')
        unnamed = {}
        for d in r['devices']:
            text = f'({d["service"] or "no service"}), {d["state"]}' + (
                f', PROBLEM {d["problem"]} ({windump.PROBLEMS.get(d["problem"], "?")}) status {d["status"]}' if d['problem'] else '')
            if d['path']:
                print('  ' * (d['depth'] + 1) + f'{d["path"]} {text}')
            else:
                unnamed[text] = unnamed.get(text, 0) + 1
        for text, count in unnamed.items():
            print(f'  and {count} nodes that have no instance path yet: {text}')
    for title, key in (('drivers of the set', 'set'), ('unloaded drivers', 'unloaded'), ('notes', 'notes')):
        if r[key]:
            print(f'\n{title}')
            for line in r[key]:
                print('  ' + line)
    print()


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('dump', nargs='+', type=Path)
    parser.add_argument('--symbols', type=Path)
    parser.add_argument('--set', action='append', default=[], type=Path)
    parser.add_argument('--download', action='store_true')
    parser.add_argument('--scan', action='store_true')
    parser.add_argument('--json', type=Path)
    args = parser.parse_args()
    symbols = Symbols(args.symbols, args.set, args.download)
    reports = []
    for path in args.dump:
        symbols.missing = []
        reports.append(report(windump.open_dump(path), symbols, args.scan))
        show(reports[-1])
    if args.json:
        args.json.write_text(json.dumps(reports, indent=1) + '\n')


if __name__ == '__main__':
    main()
