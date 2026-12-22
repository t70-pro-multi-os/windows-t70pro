#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""ACPI as Windows saw it: prints one report of acpi-report.ps1, or what changed between two.

    acpi-compare.py REPORT [--build DIR]...        the report as text
    acpi-compare.py OLD NEW [--build DIR]...       old tables against new tables

REPORT is the folder acpi-report.ps1 wrote (acpi-report.json, acpi-tables/, powercfg reports).
--build names a folder below which the compiled tables of the firmware build lie (*.aml, *.acpi):
the tables Windows read back are compared with them byte by byte. With two reports the build
belongs to NEW. Values that change from one minute to the next (temperatures, charge, current
frequency) are printed for one report and left out of a comparison.
"""
import argparse
import json
import struct
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import acpiaml  # noqa: E402
from windump import PROBLEMS  # noqa: E402

LEVELS = {0: 'information', 1: 'critical', 2: 'error', 3: 'warning', 4: 'information', 5: 'verbose'}
STATES = {0: 'unspecified', 1: 'S0', 2: 'S1', 3: 'S2', 4: 'S3', 5: 'S4', 6: 'S5'}
ROLES = {'PNP0C0D': 'lid', 'PNP0C0C': 'power button', 'PNP0C0E': 'sleep button', 'ACPI0011': 'button array', 'PNP0C40': 'button array',
         'ACPI000E': 'time and alarm', 'PNP0C0A': 'battery', 'ACPI0003': 'power source', 'PNP0C09': 'embedded controller',
         'ACPI000D': 'power meter', 'PNP0C0B': 'fan', 'MSFT0101': 'TPM'}
# FADT fields the firmware fills in when it installs the table: FIRMWARE_CTRL, DSDT, X_FIRMWARE_CTRL, X_DSDT.
FILLED = {'FACP': [(36, 44), (132, 148)]}


def short(path):
    """\\_SB_.TPM_ and \\_SB.TPM as one spelling."""
    parts = path if isinstance(path, list) else path.lstrip('\\').split('.')
    return '\\' + '.'.join(p.rstrip('_') or '_' for p in parts)


def table_key(data):
    signature = data[:4].decode('latin1')
    return signature + (' ' + data[16:24].rstrip(b'\0 ').decode('latin1') if len(data) >= 36 and signature != 'FACS' else '')


def difference(seen, built, signature):
    if seen == built:
        return 'same as'
    if len(seen) != len(built):
        return f'{len(seen)} bytes, differs in length from the {len(built)} bytes of'
    filled = [i for a, b in FILLED.get(signature, []) for i in range(a, b)] + [9]
    spots = [i for i in range(len(seen)) if seen[i] != built[i] and i not in filled]
    if not spots:
        return 'same (but for the checksum' + (' and the addresses the firmware fills in)' if signature in FILLED else ')') + ' as'
    runs = []
    for i in spots:
        if runs and i == runs[-1][1] + 1:
            runs[-1][1] = i
        else:
            runs.append([i, i])
    where = ', '.join(f'{a:#x}' if a == b else f'{a:#x}-{b:#x}' for a, b in runs[:6]) + (' ...' if len(runs) > 6 else '')
    return f'{len(spots)} bytes differ (offset {where}) from'


def overlaps(ranges, related=lambda a, b: False):
    """Pairs of (owner, first, last) from different owners that share addresses."""
    ranges, out = sorted(ranges, key=lambda r: (r[1], r[2])), []
    for i, (owner, first, last) in enumerate(ranges):
        for other, start, end in ranges[i + 1:]:
            if start > last:
                break
            if other != owner and not related(owner, other):
                out.append((owner, other, start, min(last, end)))
    return out


def energy(path):
    """The entries of powercfg's energy report: {'severity: name': details}."""
    out = {}
    try:
        root = ET.parse(path).getroot()
    except (OSError, ET.ParseError):
        return out
    plain = lambda e: e.tag.rpartition('}')[2]
    for entry in (e for e in root.iter() if plain(e) == 'LogEntry'):
        parts = {plain(c): (c.text or '').strip() for c in entry}
        details = [{plain(c): (c.text or '').strip() for c in d} for d in entry.iter() if plain(d) == 'Detail']
        values = '; '.join(f'{d.get("Name", "")} {d.get("Value", "")}'.strip() for d in details)
        key = f'{parts.get("Severity", "?")}: {parts.get("Name", "?")}'
        while key in out:
            key += ' (again)'
        out[key] = (parts.get('Description', '') + (' [' + values + ']' if values else '')).strip()
    return out


def facts(folder, build):
    """({section: {key: text}}, {section: {key: text}} of momentary values, [notes]) of one report."""
    folder = Path(folder)
    report = json.loads((folder / 'acpi-report.json').read_text('utf-8-sig'))
    f, now, notes = {}, {}, []
    system = report['system']
    f['system'] = {k: str(system[k]) for k in ('manufacturer', 'model', 'firmware', 'firmwareDate', 'build', 'processors', 'memoryMB')}
    now['system'] = {'report written': report['time'], 'started': system['bootTime']}

    # Tables: what Windows holds, against the build.
    built = {}
    for root in build:
        for path in sorted(Path(root).rglob('*')):
            if path.suffix in ('.aml', '.acpi') and path.is_file():
                data = path.read_bytes()
                if len(data) >= 36 and struct.unpack_from('<I', data, 4)[0] == len(data):
                    built.setdefault(table_key(data), []).append((path, data))
    tables, blocks, used = {}, [], set()
    for t in report['tables']:
        data = (folder / 'acpi-tables' / t['file']).read_bytes()
        key = table_key(data)
        while key in tables:
            key += ' (again)'
        text = f'{len(data)} bytes, revision {t["revision"]}, sha256 {t["sha256"][:12]}'
        if build:
            same = [c for c in built.get(table_key(data), []) if c[1] == data]
            match = same or built.get(table_key(data)) or [c for k, v in built.items() if k.split()[0] == t['signature'] and k not in tables for c in v][:1]
            if match:
                used.add(table_key(match[0][1]))
                text += f'; {difference(data, match[0][1], t["signature"])} {match[0][0].name}'
            else:
                text += '; no file in the build (the firmware makes it at run time)'
        tables[key] = text
        if t['signature'] in ('DSDT', 'SSDT'):
            blocks.append((key, data))
    for key in sorted(set(built) - used):
        tables[key] = f'NOT in Windows; the build has {built[key][0][0].name} ({len(built[key][0][1])} bytes)'
    f['table'] = tables

    # Namespace: every object of the tables with the device node Windows made for it.
    blocks.sort(key=lambda b: not b[0].startswith('DSDT'))
    found, problems = acpiaml.objects(blocks)
    notes += problems
    nodes = {short(d['acpiPath']): d for d in report['devices'] if d.get('acpiPath')}
    by_id = {d['id']: d for d in report['devices']}
    name_of = lambda d: short(d['acpiPath']) if d.get('acpiPath') else d['id']

    def node(d):
        started = int(d.get('nodeStatus') or '0', 16) & 8
        text = 'started' if started and not d['problem'] else f'problem {d["problem"]} ({PROBLEMS.get(d["problem"], "?")}) status {d["problemStatus"]}' \
            if d['problem'] else 'not started'
        driver = ' '.join(str(d[k]) for k in ('service', 'inf', 'driverVersion') if d.get(k))
        return f'{text}; {driver or "no driver"}'

    known = {short(o.path) for o in found}

    def target(name):
        """The object a name in a package means: a single segment is searched in the enclosing
        scopes (ACPI 6.5, 5.3), and the tables were read without that search."""
        parts = short(name).lstrip('\\').split('.')
        while len(parts) > 1 and '\\' + '.'.join(parts) not in known:
            del parts[-2]
        return '\\' + '.'.join(parts)

    f['object'], f['device'], f['role'] = {}, {}, {}
    memory, interrupts, waits = [], {}, {}
    for o in found:
        path, n = short(o.path), o.names
        crs = n.get('_CRS')
        items = acpiaml.resources(crs) if isinstance(crs, bytes) else []
        for kind, text, first, last in items:
            if kind == 'memory':
                memory.append((path, first, last))
            elif kind == 'interrupt':
                interrupts.setdefault(first, []).append((path, 'exclusive' in text))
        ids = ' '.join(filter(None, [o.hid(), acpiaml.eisa(n.get('_CID')) and 'cid ' + acpiaml.eisa(n.get('_CID'))]))
        facts_ = [o.kind, ids] + [f'{k[1:].lower()} {n[k]}' for k in ('_UID', '_ADR') if isinstance(n.get(k), (int, str))]
        facts_ += [f'_STA {n["_STA"]:#x}' if isinstance(n.get('_STA'), int) else '_STA method' if '_STA' in n else '']
        facts_ += ['_CRS method' if crs == 'method' else '', '' if o.exact else '(found by search)']
        if isinstance(n.get('_DEP'), list):
            waits[path] = [target(name) for name in n['_DEP'] if isinstance(name, str)]
        other = ' '.join(sorted(k for k in n if k not in ('_HID', '_CID', '_UID', '_ADR', '_STA', '_CRS') and (k != '_DEP' or path not in waits)))
        f['object'][path] = '\n'.join([' '.join(filter(None, facts_)) + f' [{o.table.split()[-1]}]'] + [t for _, t, _, _ in items]
                                      + ['_DEP ' + ' '.join(waits.get(path, []))] * (path in waits) + ([other] if other else []))
        if o.kind != 'PowerResource':
            d = nodes.get(path)
            f['device'][path] = node(d) if d else 'no device node'
        for hid in filter(None, [o.hid()] + (acpiaml.eisa(n.get('_CID')) or '').split()):
            if hid in ROLES:
                f['role'][f'{ROLES[hid]} {path}'] = f['device'].get(path, '')
    for path, wanted in waits.items():                      # what a device that did not come waits for
        if f['device'].get(path, '').startswith(('problem 51', 'no device node')):
            f['device'][path] += '; its _DEP: ' + ', '.join(f'{w} ({f["device"].get(w, "no such object").split(";")[0]})' for w in wanted)
    for d in report['devices']:
        if d.get('acpiPath') and short(d['acpiPath']) not in f['object']:
            f['device'][f'{short(d["acpiPath"])} ({d["id"]})'] = node(d) + '; no object in the tables read'
        elif d['problem'] and not d.get('acpiPath'):
            f['device'][d['id']] = node(d)

    # Resources: what the tables claim twice, and what Windows gave out twice.
    conflicts = {}
    for a, b, first, last in overlaps(memory):
        conflicts[f'tables: memory {first:#x}-{last:#x}'] = f'{a} and {b}'
    for number, users in sorted(interrupts.items()):
        owners = sorted({u[0] for u in users})
        if len(owners) > 1 and any(u[1] for u in users):
            conflicts[f'tables: interrupt {number}'] = ' and '.join(owners) + ' (at least one exclusive)'

    def related(a, b):
        for child, other in ((a, b), (b, a)):
            seen = set()
            while child in by_id and child not in seen:
                seen.add(child)
                child = by_id[child].get('parent')
                if child == other:
                    return True
        return False

    given = [(r['device'], int(r['start'], 16), int(r['end'], 16)) for r in report['resources'] if r.get('kind') == 'memory' and r.get('end')]
    for a, b, first, last in overlaps(given, related):
        conflicts[f'Windows: memory {first:#x}-{last:#x}'] = ' and '.join(name_of(by_id[x]) if x in by_id else x for x in (a, b))
    for d in report['devices']:
        if d['problem'] == 12:
            conflicts[f'Windows: problem 12 {name_of(d)}'] = node(d)
    f['conflict'] = conflicts

    # Events: one line per provider and id.
    groups = {}
    for e in report['events']:
        groups.setdefault((e['provider'], e['id']), []).append(e)
    f['event'], now['event'] = {}, {}
    for (provider, number), items in sorted(groups.items(), key=lambda g: (min(e['level'] or 4 for e in g[1]), g[0])):
        level = min(e['level'] or 4 for e in items)
        acpi = provider in ('ACPI', 'Microsoft-Windows-ACPI', 'Microsoft-Windows-Kernel-Acpi') or any('AMLI' in (e['text'] or '') for e in items)
        if level <= 3 or acpi:
            first = min(items, key=lambda e: e['time'])
            text = ' '.join((first['text'] or ' '.join(first['data'])).split())
            f['event'][f'{provider} {number}'] = f'{len(items)} x {LEVELS.get(level, level)}: {text[:260]}'
        else:
            now['event'][f'{provider} {number}'] = f'{len(items)} x {LEVELS.get(level, level)}'

    # Power.
    power = report['power']
    caps = power['capabilities']
    f['sleep'] = {'states': ' '.join(s for s in ('S1', 'S2', 'S3', 'S4', 'S5') if caps.get('System' + s)) or 'none',
                  'modern standby (AoAc)': str(caps.get('AoAc')), 'fast startup (Hiberboot)': str(caps.get('Hiberboot')),
                  'hibernation file': str(caps.get('HiberFilePresent')),
                  'present': ' '.join(k[:-7] for k in ('PowerButtonPresent', 'SleepButtonPresent', 'LidPresent', 'WakeAlarmPresent', 'SystemBatteriesPresent') if caps.get(k)) or 'none',
                  'wake': ', '.join(f'{k} {STATES.get(caps.get(k), caps.get(k))}' for k in ('RtcWake', 'AcOnLineWake', 'SoftLidWake', 'MinDeviceWakeState', 'DefaultLowLatencyWake')),
                  'thermal control': str(caps.get('ThermalControl')), 'processor throttle': str(caps.get('ProcessorThrottle')),
                  'powercfg /a': power['sleepStates']}
    f['wake'] = {'armed': power['wakeArmed'], 'programmable': power['wakeProgrammable'], 'from any state': power['wakeFromAny']}
    now['wake'] = {'last wake': power['lastWake'], 'timers': power['wakeTimers'], 'requests': power['requests']}
    f['processor'] = {f'{p["number"]}': f'max {p["maxMhz"]} MHz, limit {p["mhzLimit"]} MHz, deepest idle state {p["maxIdleState"]}' for p in power['processors']}
    now['processor'] = {f'{p["number"]}': f'{p["currentMhz"]} MHz, idle state {p["currentIdleState"]}' for p in power['processors']}
    for c in power['processorCounters']:
        now['processor'][f'counters {c["Name"]}'] = ', '.join(f'{k} {c[k]}' for k in c if k != 'Name' and c[k] is not None)

    # Thermal zones, batteries, powercfg's own reports.
    kelvin = lambda tenths: f'{tenths / 10 - 273.15:.1f} C' if tenths else 'none'
    f['thermal zone'], now['thermal zone'] = {}, {}
    for z in report['thermal']['acpiZones']:
        f['thermal zone'][z['InstanceName']] = (f'critical {kelvin(z["CriticalTripPoint"])}, passive {kelvin(z["PassiveTripPoint"])}, '
                                                f'TC1 {z["ThermalConstant1"]}, TC2 {z["ThermalConstant2"]}, period {z["SamplingPeriod"]}')
        now['thermal zone'][z['InstanceName']] = kelvin(z['CurrentTemperature'])
    for z in report['thermal']['zones']:
        f['thermal zone'].setdefault(z['Name'], 'counter only')
        now['thermal zone'][z['Name'] + ' (counter)'] = (f'{kelvin(z["HighPrecisionTemperature"])}, passive limit {z["PercentPassiveLimit"]} %, '
                                                        f'throttle reasons {z["ThrottleReasons"]}')
    battery = report['battery']
    f['battery'] = {b['InstanceName']: ', '.join(f'{k} {b[k]}' for k in b if k not in ('InstanceName', 'SerialNumber') and b[k] is not None) for b in battery['static']}
    for b in battery['fullCharged']:
        f['battery'][b['InstanceName']] = f['battery'].get(b['InstanceName'], '') + f', full charge {b["FullChargedCapacity"]}'
    now['battery'] = {b['InstanceName']: ', '.join(f'{k} {b[k]}' for k in b if k != 'InstanceName') for b in battery['status']}
    now['battery'].update({b['DeviceID'].strip() + ' (Win32_Battery)': ', '.join(f'{k} {b[k]}' for k in b if k != 'DeviceID') for b in battery['batteries']})
    f['energy report'] = energy(folder / 'energy-report.xml') or {'powercfg /energy': power['energy']}
    f['sleep study'] = {'powercfg /sleepstudy': power['sleepStudy'] if not (folder / 'sleepstudy.xml').exists() else 'written: sleepstudy.xml'}
    return f, now, notes


def lines(key, text, mark='  '):
    first, *rest = str(text).splitlines() or ['']
    return [f'{mark}{key}: {first}'] + [f'{" " * len(mark)}    {r}' for r in rest]


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('report', nargs='+', type=Path, help='one folder of acpi-report.ps1, or the old and the new one')
    ap.add_argument('--build', action='append', default=[], type=Path, help='folder with the compiled tables of the firmware build')
    a = ap.parse_args()
    if len(a.report) > 2:
        ap.error('one report or two')
    new, now, notes = facts(a.report[-1], a.build)
    if len(a.report) == 1:
        for section, entries in new.items():
            if section == 'device':                         # the others stand with their object
                entries = {k: v for k, v in entries.items() if k not in new['object']}
                section = 'device nodes without an object, or with a problem and outside the namespace'
            print(f'== {section} ({len(entries)}) ==')
            for key, text in entries.items():
                if section == 'object' and key in new['device']:
                    first, _, rest = text.partition('\n')
                    text = f'{first}  ->  {new["device"][key]}' + ('\n' + rest if rest else '')
                print('\n'.join(lines(key, text)))
            for key, text in now.get(section, {}).items():
                print('\n'.join(lines(key, text, '  now ')))
        if notes:
            print('\n'.join(['== not followed in the tables =='] + ['  ' + n for n in notes]))
        return
    old = facts(a.report[0], [])[0]
    changed = 0
    for section in new:
        before, after = old.get(section, {}), new[section]
        if section == 'table':
            # The build comparison belongs to the new report only.
            before, after = ({k: v.split(';')[0] for k, v in t.items() if not v.startswith('NOT in Windows')} for t in (before, after))
        out = []
        for key in dict.fromkeys(list(before) + list(after)):
            if key not in after:
                out += lines(key, before[key], '- ')
            elif key not in before:
                out += lines(key, after[key], '+ ')
            elif before[key] != after[key]:
                out += lines(key, before[key], '< ') + lines(key, after[key], '> ')
        changed += bool(out)
        print(f'== {section}: ' + (f'{len(after)} entries, no change ==' if not out else 'changes (- old only, + new only, < old, > new) =='))
        print('\n'.join(out), end='\n' if out else '')
    sys.exit(1 if changed else 0)


if __name__ == '__main__':
    main()
