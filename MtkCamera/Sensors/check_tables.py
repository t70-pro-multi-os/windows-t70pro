#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Sanity check of the generated sensor tables against the driver sources.

Usage: check_tables.py [ROOT]   (ROOT as for gen_sensor_tables.py)

Independently of the generator's interpreter:
  - parses each out/<sensor>_tables.c and prints every table with its entry,
    write and delay counts; checks the MTK_SENSOR_TABLE counts;
  - checks the first and last register pair of every table against the
    source line recorded in out/sensors.json (re-reading the source text);
  - checks every entry against the source line in its comment: the address
    and value literals (or a macro) must be on that line, delays must be an
    mdelay()/msleep() of that many ms;
  - checks that every verbatim block of out/control.c equals the source
    lines it names.
Exit status 1 on any mismatch.
"""

import json
import re
import sys
from pathlib import Path

ROOT = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else Path(__file__).resolve().parent.parent
IMG = ROOT / 'src/drivers/misc/mediatek/imgsensor'
OUT = ROOT / 'out'

_cache = {}


def src_lines(rel):
    if rel not in _cache:
        raw = (IMG / rel).read_bytes()
        try:
            text = raw.decode('utf-8')
        except UnicodeDecodeError:
            text = raw.decode('gb18030')
        _cache[rel] = text.split('\n')
    return _cache[rel]


def literals(line):
    code = line.split('//')[0]
    code = re.sub(r'/\*.*?\*/', ' ', code)
    return [int(x, 16) if x.lower().startswith('0x') else int(x)
            for x in re.findall(r'\b(0[xX][0-9a-fA-F]+|\d+)\b', code)], code


def parse_tables(text):
    tables = {}
    for m in re.finditer(r'const MTK_SENSOR_(REG|RMW) (\w+)\[\] = \{\n(.*?)\n\};', text, re.S):
        kind, name, body = m.groups()
        ents = []
        for ln in body.split('\n'):
            e = re.match(r'\s*\{ (MTK_SENSOR_REG_DELAY|0x[0-9A-F]+), (0x[0-9A-F]+|\d+)(?:, (0x[0-9A-F]+))? \}, '
                         r'/\* (\d+)', ln)
            if not e:
                raise SystemExit('cannot parse entry of %s: %r' % (name, ln))
            a, v, o, line = e.groups()
            ents.append({'delay': a == 'MTK_SENSOR_REG_DELAY', 'a': None if a == 'MTK_SENSOR_REG_DELAY' else int(a, 16),
                         'v': int(v, 0), 'or': int(o, 16) if o else None, 'line': int(line)})
        tables[name] = (kind, ents)
    counts = {m.group(1): int(m.group(3)) for m in
              re.finditer(r'const MTK_SENSOR_(?:RMW_)?TABLE (\w+)Table = \{ (\w+), (\d+)u \};', text)}
    return tables, counts


def main():
    sj = json.loads((OUT / 'sensors.json').read_text())
    index = sj['tables']
    bad = []
    tables = {}
    counts = {}
    sensor_file = {s['table_prefix']: s['driver_file'] for s in sj['sensors']}
    for prefix in sensor_file:
        path = OUT / f'{prefix.lower()}_tables.c'
        sensor_tables, sensor_counts = parse_tables(path.read_text())
        for name, table in sensor_tables.items():
            if name in tables or index.get(name, {}).get('sensor') != prefix:
                bad.append(f'{path.name}: unexpected or duplicate table {name}')
            tables[name] = table
        counts.update(sensor_counts)
    print('%-30s %5s %6s %6s  %-26s %-26s' % ('table', 'count', 'writes', 'delays', 'first (addr, value)',
                                              'last (addr, value)'))
    for name, (kind, ents) in tables.items():
        meta = index.get(name)
        if meta is None:
            bad.append('%s: not in sensors.json' % name)
            continue
        if counts.get(name) != len(ents) or meta['count'] != len(ents):
            bad.append('%s: count %s / json %s / entries %d' % (name, counts.get(name), meta['count'], len(ents)))
        rel = sensor_file[meta['sensor']]
        lines = src_lines(rel)
        writes = [e for e in ents if not e['delay']]
        delays = [e for e in ents if e['delay']]
        # every entry against its source line
        for e in ents:
            ln = lines[e['line'] - 1]
            lits, code = literals(ln)
            if e['delay']:
                if not re.search(r'\b(mdelay|msleep)\s*\(\s*%d\s*\)' % e['v'], code):
                    bad.append('%s: delay %d not at %s:%d' % (name, e['v'], rel, e['line']))
                continue
            if kind == 'RMW':
                k = e['line']
                stmt = ln
                while ';' not in stmt.split('//')[0] and k < len(lines):
                    stmt += ' ' + lines[k]
                    k += 1
                lits, code = literals(stmt)
                if not (e['a'] in lits and e['v'] in lits and e['or'] in lits and 'read_cmos_sensor' in code):
                    bad.append('%s: rmw 0x%x not at %s:%d' % (name, e['a'], rel, e['line']))
                continue
            if e['a'] not in lits:
                bad.append('%s: address 0x%x not on %s:%d %r' % (name, e['a'], rel, e['line'], ln.strip()))
                continue
            rest = lits[lits.index(e['a']) + 1:]
            nxt = literals(lines[e['line']])[0] if e['line'] < len(lines) else []
            if e['v'] not in rest and e['v'] not in nxt and not re.search(r'[A-Z_]{4,}\s*[,)]', code):
                bad.append('%s: value 0x%x not on %s:%d %r' % (name, e['v'], rel, e['line'], ln.strip()))
        # first / last pairs as recorded by the generator
        if kind == 'REG' and writes:
            for which, e in (('first', writes[0]), ('last', writes[-1])):
                ref = meta[which]
                if ref['pair'] != [e['a'], e['v']] or ref['line'] != e['line']:
                    bad.append('%s: %s pair %s@%d vs json %s@%d' % (name, which, [e['a'], e['v']], e['line'],
                                                                     ref['pair'], ref['line']))
                lits, _ = literals(src_lines(ref['file'])[ref['line'] - 1])
                vl = ref.get('value_line', ref['line'])
                vlits, _ = literals(src_lines(ref['file'])[vl - 1])
                if ref['pair'][0] not in lits or (ref['pair'][1] not in vlits and
                                                  not re.search(r'[A-Z_]{4,}', ref.get('text', ''))):
                    bad.append('%s: %s pair not found at %s:%d' % (name, which, ref['file'], ref['line']))
        fmt = lambda e: '(0x%04X, 0x%02X) L%d' % (e['a'], e['v'], e['line']) if e else '-'
        print('%-30s %5d %6d %6d  %-26s %-26s' % (name, len(ents), len(writes), len(delays),
                                                  fmt(writes[0]) if writes else '-',
                                                  fmt(writes[-1]) if writes else '-'))
    for name in index:
        if name not in tables:
            bad.append('%s: in sensors.json but missing from the sensor source files' % name)
    # control.c verbatim blocks
    ctl = (OUT / 'control.c').read_text().split('\n')
    nblocks = 0
    i = 0
    while i < len(ctl):
        m = re.match(r'/\* ---- (.*?): (\S+) lines (\d+)-(\d+)( \(source is .*\))? ---- \*/$', ctl[i])
        if m:
            rel, a, b = m.group(2), int(m.group(3)), int(m.group(4))
            if ctl[i + 1] != '#if 0':
                bad.append('control.c:%d: block not in #if 0' % (i + 1))
            body = ctl[i + 2:i + 2 + (b - a + 1)]
            if ctl[i + 2 + (b - a + 1)] != '#endif':
                bad.append('control.c:%d: block length mismatch' % (i + 1))
            want = [x.rstrip('\r') for x in src_lines(rel)[a - 1:b]]
            if body != want:
                bad.append('control.c:%d: %s %d-%d differs from source' % (i + 1, rel, a, b))
            nblocks += 1
            i += 2 + (b - a + 1)
        i += 1
    print('\n%d tables, %d control.c blocks checked' % (len(tables), nblocks))
    if bad:
        print('\nMISMATCHES:')
        for b in bad:
            print('  ' + b)
        sys.exit(1)
    print('all checks passed')


if __name__ == '__main__':
    main()
