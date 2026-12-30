#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Generate C register tables, a parameter sheet, verbatim control-code
quotes and power sequences for the T70 Pro MediaTek imgsensor (v1_1)
sensor drivers, for a Windows camera driver.

Usage: gen_sensor_tables.py [ROOT]
  ROOT defaults to the parent of this script's directory and must contain
  src/drivers/misc/mediatek/imgsensor (git archive of the t70pro branch).
  Writes ROOT/out/MtkSensorTables.h, one <sensor>_tables.c per sensor,
  and sensors.json, control.c and power_sequences.json.

No register value is typed in here: tables come from the driver sources,
run through a small C interpreter (cparse.py) that executes the functions
the stock module runs - open(), control() -> preview()/capture()/...,
streaming_control() - with the driver's own static state, so procedural
writes, delays, helper calls, #if branches and run-time branches resolve the
way the built module does.
"""

import copy
import hashlib
import json
import re
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from cparse import (UNK, GenError, Interp, Preprocessor, Unit, Unknown,  # noqa: E402
                    evaluate, ConstCtx, node_text, parse_init_list, read_source,
                    strip_comments, tokenize, ExprParser)

ROOT = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else Path(__file__).resolve().parent.parent
IMG = ROOT / 'src/drivers/misc/mediatek/imgsensor'
V11 = IMG / 'src/common/v1_1'
INC = IMG / 'inc'
OUT = ROOT / 'out'
REPO = '~/t70-kleaf/git/t70pro-kernel_device_modules-6.12'
REPO_BRANCH = 't70pro'

# Table name prefix and board placement.  The slot, I2C bus and enable lists
# are the board's (cam*_enable_sensor of the imgsensor DT node; I2C buses from
# the task brief); everything else is read from the sources.
SENSORS = [
    dict(dir='ov13b10main_mipi_raw', c='ov13b10mipiraw_Sensor.c', h=['ov13b10mipiraw_Sensor.h'],
         prefix='Ov13b10', slot='MAIN (cam0)', bus='I2C8', enabled=True),
    dict(dir='ov13855_mipi_raw', c='ov13855mipiraw_Sensor.c', h=['ov13855mipiraw_Sensor.h'],
         prefix='Ov13855', slot='MAIN (cam0)', bus='I2C8', enabled=True),
    dict(dir='ov8856_mipi_raw', c='ov8856mipiraw_Sensor.c', h=['ov8856mipiraw_Sensor.h'],
         prefix='Ov8856', slot='SUB (cam1)', bus='I2C4', enabled=True, otp='ov8856_otp.h'),
    dict(dir='ov08d10_mipi_raw', c='ov08d10_mipi_raw_Sensor.c', h=['ov08d10_mipi_raw_Sensor.h'],
         prefix='Ov08d10', slot='SUB (cam1)', bus='I2C4', enabled=True),
    dict(dir='gc6153_mipi_raw', c='gc6153_mipi_raw.c', h=['gc6153_mipi_raw.h'],
         prefix='Gc6153', slot='MAIN2 (cam2)', bus='I2C2', enabled=True),
    dict(dir='gc030a_mipi_raw', c='gc030amipi_Sensor.c', h=['gc030amipi_Sensor.h'],
         prefix='Gc030a', slot='MAIN2 (cam2)', bus='I2C2', enabled=True),
    dict(dir='gc05a2f_mipi_raw', c='gc05a2fmipi_Sensor.c', h=['gc05a2fmipi_Sensor.h'],
         prefix='Gc05a2f', slot=None, bus=None, enabled=False),
]
BOARD_ENABLE = {
    'MAIN (cam0)': 'ov13855_mipi_raw ov13b10main_mipi_raw',
    'SUB (cam1)': 'ov08d10_mipi_raw ov8856_mipi_raw',
    'MAIN2 (cam2)': 'gc6153_mipi_raw gc030a_mipi_raw',
}

SCENARIOS = {
    'MSDK_SCENARIO_ID_CAMERA_PREVIEW': ('Preview', 'pre'),
    'MSDK_SCENARIO_ID_CAMERA_CAPTURE_JPEG': ('Capture', 'cap'),
    'MSDK_SCENARIO_ID_VIDEO_PREVIEW': ('NormalVideo', 'normal_video'),
    'MSDK_SCENARIO_ID_HIGH_SPEED_VIDEO': ('HsVideo', 'hs_video'),
    'MSDK_SCENARIO_ID_SLIM_VIDEO': ('SlimVideo', 'slim_video'),
}
for _n in range(1, 16):
    SCENARIOS['MSDK_SCENARIO_ID_CUSTOM%d' % _n] = ('Custom%d' % _n, 'custom%d' % _n)

BAYER = {'SENSOR_OUTPUT_FORMAT_RAW_B': ('B', 'BGGR'), 'SENSOR_OUTPUT_FORMAT_RAW_Gb': ('Gb', 'GBRG'),
         'SENSOR_OUTPUT_FORMAT_RAW_Gr': ('Gr', 'GRBG'), 'SENSOR_OUTPUT_FORMAT_RAW_R': ('R', 'RGGB')}

# Page-select register of the 8-bit-address sensors (GalaxyCore 0xfe,
# OmniVision OV08D10 0xfd).  Used only to derive a stream-off counterpart for
# drivers without streaming_control() and to annotate pages; never emitted.
PAGE_REG = {'Gc6153': 0xfe, 'Gc030a': 0xfe, 'Ov08d10': 0xfd}

# Human summaries of the control code (the code itself is quoted verbatim in
# out/control.c).  Kept short; every statement here is checked against the
# quoted functions.
NOTES = {
    'Ov13b10': {
        'id_formula': '(R(0x300a) << 16) | (R(0x300b) << 8) | R(0x300c) == 0x560d42; no offset',
        'gain_format': 'gain2reg: reg = gain * 256 / BASEGAIN(64) (1x = 0x100), clamped to 0x100..0xf80 '
                       '(15.5x); written as 0x3508 = reg >> 8, 0x3509 = reg & 0xff',
        'shutter_format': 'lines, forced even; 0x3500 = s >> 16, 0x3501 = (s >> 8) & 0xff, 0x3502 = s & 0xff; '
                          'frame length 0x380e = (fl >> 8) & 0x7f, 0x380f = fl & 0xff (also forced even)',
        'mirror': 'no set_mirror_flip(); orientation comes from 0x3820 in the mode tables '
                  '(0x8b binned, 0x88 full size); imgsensor.mirror is never applied',
        'other': ['get_imgsensor_id() retries the first address twice, the next ones once (retry = 1 '
                  'after i++); open() retries the first address once and the next ones twice',
                  'stream on/off: streaming_control() writes 0x0100 then mdelay(10) in both directions; '
                  'SET_STREAMING_RESUME first calls set_shutter(feature value) when it is non-zero'],
    },
    'Ov13855': {
        'id_formula': '(R(0x300B) << 8) | R(0x300C) == 0xD855; no offset',
        'gain_format': 'gain2reg: reg = gain * 2 (1x = 0x80), max 0x7c0 (15.5x), no lower clamp; '
                       '0x3508 = reg >> 8, 0x3509 = reg & 0xff',
        'shutter_format': 'lines, forced even; 0x3500 = (s >> 12) & 0x0f, 0x3501 = (s >> 4) & 0xff, '
                          '0x3502 = (s << 4) & 0xf0; frame length 0x380e = (fl >> 8) & 0x7f, 0x380f = fl & 0xff '
                          '(set_dummy() writes 0x380e without the 0x7f mask)',
        'mirror': 'set_mirror_flip() read-modify-writes 0x3820 bits 3..4 (mask 0xE7); called after every '
                  'mode setting with imgsensor.mirror = IMAGE_NORMAL, which sets bit 3 (0x08)',
        'other': ['capture_setting() keeps static state: it writes its registers (and the first mdelay(20)) '
                  'only when currefps differs from the previous capture call (open() resets the state); '
                  'a repeated capture with the same fps only does the final mdelay(20). The Capture '
                  'tables are the first-call sequence.',
                  'open() reads 0x36f0 (0x06 = ECO silicon) for a log message only',
                  'stream on/off: streaming_control() writes 0x0100 then mdelay(10); SET_STREAMING_RESUME '
                  'first calls set_shutter(feature value) when it is non-zero'],
    },
    'Ov8856': {
        'id_formula': '(R(0x300B) << 8) | R(0x300C) == 0x885A; no offset. get_imgsensor_id() answers only '
                      'when cust_get_imgsensor_alive_idx() == IMGSENSOR_SENSOR_IDX_SUB (slot SUB)',
        'gain_format': 'set_gain: gain clamped to BASEGAIN..16*BASEGAIN (64..1024), reg = gain * 2 '
                       '(1x = 0x80); 0x3508 = reg >> 8, 0x3509 = reg & 0xff. Note imgsensor_info.min_gain/'
                       'max_gain say 73/4096, wider than this clamp',
        'shutter_format': 'lines; frame length rounded up to even; 0x3502 = (s << 4) & 0xff, '
                          '0x3501 = (s >> 4) & 0xff, 0x3500 = (s >> 12) & 0x0f; frame length 0x380e = fl >> 8, '
                          '0x380f = fl & 0xff',
        'mirror': 'set_mirror_flip() read-modify-writes 0x3820, 0x3821, 0x502e, 0x5001, 0x5004 and 0x376b; '
                  'called after every mode setting (after the setting has already written 0x0100 = 1, '
                  'i.e. while streaming) with imgsensor.mirror = IMAGE_NORMAL',
        'other': ['no streaming_control() and no STREAMING_SUSPEND/RESUME feature: every mode setting '
                  'starts with 0x0100 = 0 and ends with 0x0100 = 1 (stream on)',
                  'open() runs read_otp() and apply_otp() from ov8856_otp.h after the init table '
                  '(quoted in control.c): OTP read and white-balance/LSC application are procedural',
                  'imgsensor_info has no mipi_pixel_rate initialisers: GET_MIPI_PIXEL_RATE returns 0 for '
                  'every mode (zero-initialised static)'],
    },
    'Ov08d10': {
        'id_formula': 'write 0xfd = 0x00 (page 0), then (R(0x00) << 8) | R(0x01) == 0x5608; no offset. '
                      'get_imgsensor_id() and open() both do the page write before every read attempt. '
                      'get_imgsensor_id() answers only when cust_get_imgsensor_alive_idx() == '
                      'IMGSENSOR_SENSOR_IDX_SUB',
        'gain_format': 'gain2reg: gain clamped to 64..992 (15.5x), reg = gain / 4 (1x = 0x10); '
                       'writes 0xfd = 0x01, 0x24 = reg, 0x01 = 0x01 (page 1, then latch)',
        'shutter_format': 'page 1 (0xfd = 0x01): 0x02 = (2s >> 16) & 0xff, 0x03 = (2s >> 8) & 0xff, '
                          '0x04 = 2s & 0xff, then 0x01 = 0x01 to latch; frame length is written as vertical '
                          'blanking 0x05/0x06 = 2 * (frame_length - vblank_convert) (0x05 masked 0x7f00 >> 8), '
                          'vblank_convert set per mode by the entry function; shutters above '
                          'max_frame_length - margin switch to a fixed long-exposure setting',
        'mirror': 'set_mirror_flip() writes 0x32 (0x00 normal, 0x01 H, 0x02 V, 0x03 HV) without selecting '
                  'a page first; it runs after every mode setting and at the end of sensor_init()',
        'other': ['stream on: 0xfd = 0x00, 0xa0 = 0x01; stream off: 0xfd = 0x00, 0xa0 = 0x00, mdelay(10); '
                  'close() also streams off',
                  'open() waits mdelay(9) before the ID probe',
                  'the 1280x720 hs_video setting in load_hs_video_setting() is inside a /* */ comment; '
                  'the built hs_video mode is 640x480 at 120 fps'],
    },
    'Gc6153': {
        'id_formula': 'return_sensor_id() returns GC6153_SENSOR_ID (0x6153) without any I2C read; the '
                      'read it replaced, (R(0xf0) << 8) | R(0xf1), is commented out. The ID check always '
                      'passes whenever slot MAIN2 probes this driver',
        'gain_format': 'gain2reg: reg = gain << 4 (1x = 0x400) clamped to 0x400..12*0x400; the highest '
                       'GC6153_AGC_Param row with reg >= threshold selects the analog step: page 0 '
                       '0xb6 = step; digital gain temp = reg * 0x400 / threshold, 0xb1 = (temp >> 8) & 0x1f, '
                       '0xb2 = temp & 0xff',
        'shutter_format': 'page 0: 0x03 = (s >> 8) & 0x3f, 0x04 = s & 0xff; frame length 0x41 = '
                          '(fl >> 8) & 0x3f, 0x42 = fl & 0xff',
        'mirror': 'no set_mirror_flip() (commented out); orientation is register 0x17 = GC6153_MIRROR '
                  '(0x80, GC6153_MIRROR_NORMAL) in the init table. A CONFIG_MID_CSCI_SUPPORT block would '
                  'rewrite 0x17 from csci properties; that option is off in this build',
        'other': ['no streaming_control(): the init table ends with page 0 0x3e = 0x00 and every mode '
                  'table is page 0 0x3e = 0x90 (MIPI output on)',
                  'reads use iReadRegI2CTiming at imgsensor_info.i2c_speed (100 kHz); burst writes too'],
    },
    'Gc030a': {
        'id_formula': '(R(0xf0) << 8) | R(0xf1) == 0x030a; no offset, no page write before the read',
        'gain_format': 'set_gain: gain (BASEGAIN 64 = 1x) is mapped to a digital pre-gain only: temp = '
                       'gain (64..90), or 64 * gain / ANALOG_GAIN_n for the bands 91/126/178/242; '
                       '0xb1 = temp >> 6, 0xb2 = (temp << 2) & 0xfc. No analog-gain register is written',
        'shutter_format': 'clamped to 6..4095; 0x04 = s & 0xff, 0x03 = (s >> 8) & 0x0f (no page write); '
                          'set_dummy() is empty, so frame length is never written',
        'mirror': 'no set_mirror_flip() (commented out); orientation is 0x17 = GC030A_MIRROR (0x54 with '
                  'GC030A_MIRROR_FLIP_ENABLE 0) plus 0x92/0x94 start offsets in the init table',
        'other': ['no streaming_control(): mode tables write page 3 0x10 = 0x90 (MIPI on) and return to page 0'],
    },
    'Gc05a2f': {
        'id_formula': '(R(0x03f0) << 8) | R(0x03f1) + 1 - by C precedence this is '
                      '(R(0x03f0) << 8) | (R(0x03f1) + 1): a chip reading 0x05, 0xa2 gives 0x05a3 = '
                      'GC05A2F_SENSOR_ID. get_imgsensor_id() answers only in slot SUB',
        'gain_format': 'set_gain: gain clamped to min_gain..max_gain (64..1024), reg = gain << 4 '
                       '(1x = 0x400), one 16-bit write to 0x0204',
        'shutter_format': '16-bit writes: frame length 0x0340 = fl & 0xfffe, shutter 0x0202 = s',
        'mirror': 'set_mirror_flip() is empty; GC05A2F_MIRROR (0x00) is not referenced by the tables',
        'other': ['not in any enable list of this board (the SUB list is ov08d10, ov8856): never probed',
                  'register tables use 16-bit address, 8-bit data (table_write_cmos_sensor); '
                  'write_cmos_sensor() sends 16-bit data (exposure, gain, frame length) and '
                  'write_cmos_sensor_8bit() 8-bit data (stream, test pattern)',
                  'stream on/off: 0x0100 = 0x01 / 0x00 with write_cmos_sensor_8bit, no delay'],
    },
}

QUOTE_FUNCS = ['read_cmos_sensor', 'write_cmos_sensor', 'write_cmos_sensor_8bit', '*table_write_cmos_sensor',
               'return_sensor_id', 'get_imgsensor_id', 'set_dummy', 'set_max_framerate', 'write_shutter',
               'set_shutter', 'set_shutter_frame_length', 'gain2reg', 'set_gain', 'set_mirror_flip',
               'streaming_control', 'set_test_pattern_mode', 'open', 'close']
OPTIONAL_FUNCS = {'write_cmos_sensor_8bit', '*table_write_cmos_sensor', 'close'}


def rel(p):
    return str(Path(p).relative_to(IMG))


def build_defines():
    """local_defines of the imgsensor_isp6s ddk module and its sensor list
    for the t70pro.config overlay (src/BUILD.bazel)."""
    text = (IMG / 'src/BUILD.bazel').read_text()
    m = re.search(r'config_cust_kernel_imgsensor\s*=\s*"([^"]*)"\s*if\s*"t70pro.config"', text)
    sensors = m.group(1).split()
    m2 = re.search(r'name\s*=\s*"imgsensor_isp6s".*?local_defines\s*=\s*\[(.*?)\]', text, re.S)
    defs = []
    for line in m2.group(1).split('\n'):
        line = line.split('#')[0]
        defs += re.findall(r'"([^"]+)"', line)
    # + v1_1_subdrvs_def_split: upper-cased names of the listed drivers that
    # have a common/v1_1/<name>/Makefile
    if 'v1_1_subdrvs_def_split' not in m2.group(0) + text[m2.end():m2.end() + 40]:
        raise GenError('BUILD.bazel: imgsensor_isp6s local_defines changed shape')
    defs += [d.upper() for d in sensors if (V11 / d / 'Makefile').exists()]
    return defs, sensors


def new_pp(defines):
    pp = Preprocessor()
    for d in defines:
        pp.define(d)
    return pp


def flatten(prefix, val, env, unit):
    if isinstance(val, dict):
        for k, v in val.items():
            if k == '_list':
                continue
            flatten(prefix + '.' + k, v, env, unit)
    elif isinstance(val, list):
        lst = []
        for i, v in enumerate(val):
            if isinstance(v, tuple):
                try:
                    lst.append(evaluate(v[1], ConstCtx(unit.const_lookup)))
                except Unknown:
                    lst.append(UNK)
            else:
                lst.append(v)
        env[prefix] = lst
    else:
        try:
            env[prefix] = evaluate(val[1], ConstCtx(unit.const_lookup))
        except Unknown:
            env[prefix] = UNK


def initial_env(unit):
    env = {'__structs__': set()}
    for name in ('imgsensor_info', 'imgsensor'):
        if name in unit.inits:
            flatten(name, unit.struct_init(name), env, unit)
            env['__structs__'].add(name)
    for name, toks in unit.statics.items():
        if toks is None:
            env[name] = 0
        else:
            try:
                env[name] = evaluate(ExprParser(toks, name).parse_all(), ConstCtx(unit.const_lookup))
            except Unknown:
                env[name] = UNK
    return env


def control_map(unit):
    """scenario constant -> entry function, from control()'s switch."""
    f = unit.funcs['control']
    sw = None

    def find(stmts):
        nonlocal sw
        for s in stmts:
            if s[0] == 'switch':
                sw = s
                return
            if s[0] == 'block':
                find(s[1])
    find(f.stmts())
    body = sw[2][1]
    res = []
    pending = []
    for s in body:
        if s[0] == 'case':
            pending.append(node_text(s[1]))
        elif s[0] == 'default':
            pending.append('default')
        elif s[0] == 'expr' and s[1][0] == 'call' and s[1][1][0] == 'name' and s[1][1][1] in unit.funcs:
            for p in pending:
                res.append((p, s[1][1][1], s[2]))
            pending = []
        elif s[0] in ('break', 'return'):
            pending = []
    return res


def crop_map(unit):
    """scenario -> imgsensor_winsize_info index, from GET_CROP_INFO."""
    text = unit.active
    m = re.search(r'\bcase\s+SENSOR_FEATURE_GET_CROP_INFO\s*:', text)
    if not m:
        return {}
    i = m.start()
    j = text.find('case SENSOR_FEATURE_', i + 10)
    seg = text[i:j if j > 0 else len(text)]
    res = {}
    pending = []
    for m in re.finditer(r'case\s+(MSDK_SCENARIO_ID_\w+)\s*:|(default)\s*:|imgsensor_winsize_info\s*\[\s*(\d+)\s*\]', seg):
        if m.group(1) or m.group(2):
            pending.append(m.group(1) or 'default')
        else:
            for p in pending:
                res[p] = int(m.group(3))
            pending = []
    return res


def i2c_format(unit):
    """Address/data byte counts from the driver's I2C helpers."""
    res = {}
    for fname in unit.funcs:
        if fname not in ('read_cmos_sensor', 'write_cmos_sensor', 'write_cmos_sensor_8bit') and \
                not fname.endswith('table_write_cmos_sensor'):
            continue
        f = unit.funcs[fname]
        txt = ' '.join(t.v for t in f.body_toks)
        info = {'lines': '%d-%d' % (f.start_line, f.end_line)}
        m = re.search(r'(iWriteRegI2C(?:Timing)?)\s*\(\s*\w+\s*,\s*(\d+)\s*,\s*([\w.]+)\s*(?:,\s*([\w.]+))?', txt)
        if m:
            info.update(call=m.group(1), bytes=int(m.group(2)),
                        speed='imgsensor_info.i2c_speed' if m.group(4) else 'IMGSENSOR_I2C_SPEED')
        m = re.search(r'(iReadRegI2C(?:Timing)?)\s*\(\s*\w+\s*,\s*(\d+)\s*,\s*\(\s*u8\s*\*\s*\)\s*&\s*\w+\s*,\s*(\d+)\s*,'
                      r'\s*[\w.]+\s*(?:,\s*([\w.]+))?', txt)
        if m:
            info.update(call=m.group(1), addr_bytes=int(m.group(2)), data_bytes=int(m.group(3)),
                        speed='imgsensor_info.i2c_speed' if m.group(4) else 'IMGSENSOR_I2C_SPEED')
        m = re.search(r'iBurstWriteReg_multi\s*\([^,]+,[^,]+,[^,]+,\s*(\d+)\s*,', txt)
        if m:
            info.update(call='iBurstWriteReg_multi', bytes_per_register=int(m.group(1)),
                        speed='imgsensor_info.i2c_speed')
            m2 = re.search(r'#\s*if\s+MULTI_WRITE', '\n'.join(unit.lines[f.start_line - 1:f.end_line]))
            if m2:
                info['multi_write'] = unit.const_lookup('MULTI_WRITE')
        res[fname] = info
    return res


# ------------------------------------------------------------- running ----

def run_from(unit, env, fname, args, overrides=None):
    it = Interp(unit, copy.deepcopy(env))
    for k, v in (overrides or {}).items():
        it.env[k] = v
    it.run(fname, args)
    return it


def segments(ops):
    """Split an op list into register-table segments, read-modify-write
    segments and opaque procedural steps."""
    segs = []
    for op in ops:
        k = op['k']
        if k in ('W', 'D'):
            kind = 'reg'
        elif k == 'RMW':
            kind = 'rmw'
        elif k == 'X':
            segs.append({'kind': 'opaque', 'ops': [op]})
            continue
        else:
            continue
        if segs and segs[-1]['kind'] == kind:
            segs[-1]['ops'].append(op)
        else:
            segs.append({'kind': kind, 'ops': [op]})
    return segs


def origin(ops):
    """Function chain summary for a list of ops: [(stack, minline, maxline, nW, nD)]."""
    out = []
    for op in ops:
        st = tuple(op['stack'])
        if out and out[-1][0] == st:
            o = out[-1]
            o[1] = min(o[1], op['line'])
            o[2] = max(o[2], op.get('vline', op['line']))
            o[3] += op['k'] in ('W', 'RMW')
            o[4] += op['k'] == 'D'
        else:
            out.append([st, op['line'], op.get('vline', op['line']), int(op['k'] in ('W', 'RMW')),
                        int(op['k'] == 'D')])
    return out


def src_ref(unit, op):
    d = {'file': unit.rel, 'line': op['line']}
    if 'vline' in op and op['vline'] != op['line']:
        d['value_line'] = op['vline']
    if 'array' in op:
        d['array'] = op['array']
    if 'text' in op:
        d['text'] = op['text']
    return d


class Sensor:
    def __init__(self, cfg, defines):
        self.cfg = cfg
        self.prefix = cfg['prefix']
        d = V11 / cfg['dir']
        pp = new_pp(defines)
        heads = [INC / 'kd_camera_typedef.h', INC / 'kd_imgsensor_errcode.h', INC / 'kd_imgsensor_define.h',
                 INC / 'kd_imgsensor.h'] + [d / h for h in cfg['h']]
        self.unit = Unit(d / cfg['c'], rel(d / cfg['c']), pp, heads)
        self.pp = pp
        self.headers = [rel(d / h) for h in cfg['h']]
        self.env0 = initial_env(self.unit)
        self.sequences = {}    # name -> dict(ops, desc, note)
        self.order = []
        self.notes = []

    def add_seq(self, name, ops, desc, assumptions=None):
        self.sequences[name] = {'ops': ops, 'desc': desc, 'assumptions': assumptions or {}}
        self.order.append(name)

    def run(self):
        u = self.unit
        P = self.prefix
        # open(): split at the ID probe
        it = run_from(u, self.env0, 'open', [])
        self.notes += it.notes
        ops = it.ops
        li = [i for i, o in enumerate(ops) if o['k'] == 'LOOP']
        if not li:
            raise GenError('%s: no ID probe loop in open()' % u.rel)
        loop = ops[li[0]]
        self.probe_effects = []
        for o in [ops[i] for i in li]:
            for e in o['effects']:
                # a write inside the ID probe is part of the ID read (page
                # select); anything else would be lost by skipping the loop
                if not e.startswith('write_cmos_sensor@'):
                    raise GenError('%s:%d: skipped loop has %s' % (u.rel, o['line'], e))
                ln = int(e.split('@')[1])
                self.probe_effects.append({'line': ln, 'text': u.lines[ln - 1].strip()})
        self.probe_line = loop['line']
        pre = [o for o in ops[:li[0]] if o['k'] in ('W', 'D', 'RMW', 'X')]
        post = [o for o in ops[li[-1] + 1:] if o['k'] in ('W', 'D', 'RMW', 'X')]
        if pre:
            self.add_seq(P + 'OpenPreIdProbe', pre, 'open() before the sensor ID probe loop (line %d)' % loop['line'])
        self.add_seq(P + 'Init', post, 'open() after the sensor ID probe loop (line %d)' % loop['line'])
        self.env_open = it.env
        # modes
        self.modes = []
        cmap = control_map(u)
        for scen, fname, line in cmap:
            if scen == 'default':
                self.default_scenario_func = fname
                continue
            mname, key = SCENARIOS[scen]
            variants = [(mname, key, {})]
            if key == 'cap':
                cap = self.env0.get('imgsensor_info.cap.max_framerate')
                cap1 = self.env0.get('imgsensor_info.cap1.max_framerate')
                body = ' '.join(t.v for t in u.funcs[fname].body_toks)
                variants = [(mname, key, {'imgsensor.current_fps': cap})]
                if cap1 not in (None, UNK, cap) and 'cap1' in body:
                    variants.append(('%s%dfps' % (mname, cap1 // 10), 'cap1', {'imgsensor.current_fps': cap1}))
            for vname, vkey, ovr in variants:
                it = run_from(u, self.env_open, fname, [UNK, UNK], ovr)
                self.notes += it.notes
                desc = 'control(%s) -> %s()' % (scen, fname)
                self.add_seq(P + vname, [o for o in it.ops if o['k'] in ('W', 'D', 'RMW', 'X')], desc,
                             {k: v for k, v in ovr.items()})
                state = {k[len('imgsensor.'):]: v for k, v in it.env.items()
                         if k.startswith('imgsensor.') and v is not UNK and self.env_open.get(k) != v}
                self.modes.append({'name': vname, 'info_key': vkey, 'scenario': scen, 'entry': fname,
                                   'control_line': line, 'seq': P + vname, 'state': state, 'assumed': ovr})
        # streaming
        if 'streaming_control' in u.funcs:
            for nm, val in (('StreamOn', 1), ('StreamOff', 0)):
                it = run_from(u, self.env_open, 'streaming_control', [val])
                self.add_seq(P + nm, [o for o in it.ops if o['k'] in ('W', 'D', 'RMW', 'X')],
                             'streaming_control(%s)' % ('KAL_TRUE' if val else 'KAL_FALSE'))
            self.stream_kind = 'streaming_control'
        else:
            self.derive_stream()

    def derive_stream(self):
        """Drivers without streaming_control(): stream-on/off counterparts
        derived (programmatically) from the mode and init tables."""
        P = self.prefix
        u = self.unit
        modes = [self.sequences[m['seq']]['ops'] for m in self.modes]
        regs = [[(o['a'], o['v']) for o in m if o['k'] == 'W'] for m in modes]
        first = modes[0]
        fw = [o for o in first if o['k'] == 'W']
        # OmniVision style: a mode setting that starts and ends with the same register
        if fw[0]['a'] != PAGE_REG.get(P) and fw[0]['a'] == fw[-1]['a'] and fw[0]['v'] != fw[-1]['v'] and \
                all(r[0][0] == fw[0]['a'] and r[-1][0] == fw[0]['a'] for r in regs if r):
            self.add_seq(P + 'StreamOnDerived', [fw[-1]],
                         'DERIVED (no streaming_control() in the driver): the last write of %s, which every '
                         'mode setting ends with' % self.modes[0]['seq'])
            self.add_seq(P + 'StreamOffDerived', [fw[0]],
                         'DERIVED (no streaming_control() in the driver): the first write of %s, which every '
                         'mode setting starts with' % self.modes[0]['seq'])
            self.stream_kind = 'derived: mode settings start with stream off and end with stream on'
            return
        # GalaxyCore style: every mode table is the same short sequence
        if all(r == regs[0] for r in regs) and P in PAGE_REG:
            pg = PAGE_REG[P]
            self.add_seq(P + 'StreamOnDerived', list(fw),
                         'DERIVED (no streaming_control() in the driver): every mode table is this sequence '
                         '(copied from %s)' % self.modes[0]['seq'])
            # off: the init table's last value of each (page, register) the on-sequence sets
            init = [o for o in self.sequences[P + 'Init']['ops'] if o['k'] == 'W']
            last = {}
            page = None
            for o in init:
                if o['a'] == pg:
                    page = o['v']
                else:
                    last[(page, o['a'])] = o
            off = []
            page = None
            ok = True
            for o in fw:
                if o['a'] == pg:
                    page = o['v']
                    off.append(o)
                else:
                    if (page, o['a']) not in last:
                        ok = False
                        self.notes.append('%s: no init value of page 0x%02x register 0x%02x; '
                                          'no derived stream-off' % (P, page, o['a']))
                        break
                    off.append(last[(page, o['a'])])
            if ok:
                self.add_seq(P + 'StreamOffDerived', off,
                             'DERIVED (no streaming_control() in the driver): the registers of %sStreamOnDerived '
                             'with the values the init table leaves in them (page writes kept)' % P)
            self.stream_kind = 'derived: every mode table switches the MIPI output on'
            return
        self.stream_kind = 'none'

    # -- extra info
    def run_variants(self, fname, values):
        res = {}
        for label, args in values:
            try:
                it = run_from(self.unit, self.env_open, fname, args)
                res[label] = [op_json(self.unit, o) for o in it.ops if o['k'] in ('W', 'D', 'RMW', 'X')]
            except (GenError, Unknown) as e:
                res[label] = 'not tabulated: %s (see control.c)' % e
        return res


def op_json(unit, o):
    if o['k'] == 'W':
        return {'write': [o['a'], o['v']], 'hex': '0x%X = 0x%X' % (o['a'], o['v']), 'line': o['line']}
    if o['k'] == 'D':
        return {'delay_ms': o['ms'], 'call': o['raw'], 'line': o['line']}
    if o['k'] == 'RMW':
        return {'rmw': {'address': o['a'], 'and_mask': o['and'], 'or_value': o['or']},
                'hex': '0x%X = (read & 0x%02X) | 0x%02X' % (o['a'], o['and'], o['or']), 'line': o['line']}
    return {'procedural_call': o['text'], 'line': o['line']}


# ------------------------------------------------------------ emitting ----

def hexa(v, bits):
    return ('0x%04X' if bits > 8 else '0x%02X') % v


def emit_tables(sensors, meta):
    """Return header text, sensor source files and the table index for sensors.json."""
    h = []
    sources = {}
    index = {}
    h.append('/* SPDX-License-Identifier: GPL-2.0-only */  /* derived from GPL sources */')
    banner = [
        '/*',
        ' * Register tables of the MediaTek imgsensor (v1_1) sensor drivers of the',
        ' * Teclast T70 Pro stock imgsensor_isp6s module.',
        ' *',
        ' * GENERATED by gen/gen_sensor_tables.py - do not edit.',
        ' * Source: %s branch %s, commit %s,' % (REPO, REPO_BRANCH, meta['commit']),
        ' *         drivers/misc/mediatek/imgsensor/src/common/v1_1/<sensor>/ (GPL-2.0).',
        ' *',
        ' * Each table is the effective register sequence the stock module executes',
        ' * for one driver entry point (open(), control(<scenario>) or',
        ' * streaming_control()), in order, with every mdelay()/msleep() as a',
        ' * {MTK_SENSOR_REG_DELAY, ms} entry.  Writes that depend on a register read',
        ' * (read-modify-write in set_mirror_flip()) are kept in MTK_SENSOR_RMW tables',
        ' * and procedural steps (OV8856 OTP) are only named in comments; the order',
        ' * of all steps is in out/sensors.json ("sequences") and in the comment above',
        ' * each table.  Entries carry the source line of the write as a comment.',
        ' *',
        ' * One table entry = one I2C register write of the stated widths.  The stock',
        ' * "burst" writes send one register per I2C message (no auto-increment).',
        ' * Tables named *Derived are not driver functions: they are copied',
        ' * programmatically from the mode/init tables for drivers that have no',
        ' * streaming_control(); see their comments.',
        ' */',
    ]
    h += banner
    h += ['#ifndef MTK_SENSOR_TABLES_H', '#define MTK_SENSOR_TABLES_H', '', '#include <stdint.h>', '',
          'typedef struct { uint16_t Address; uint16_t Value; } MTK_SENSOR_REG;',
          '#define MTK_SENSOR_REG_DELAY 0xFFFFu   /* entry {MTK_SENSOR_REG_DELAY, ms}: sleep ms */',
          'typedef struct { const MTK_SENSOR_REG *Regs; uint16_t Count; } MTK_SENSOR_TABLE;', '',
          '/* Read-modify-write: Address = (read(Address) & AndMask) | OrValue. */',
          'typedef struct { uint16_t Address; uint8_t AndMask; uint8_t OrValue; } MTK_SENSOR_RMW;',
          'typedef struct { const MTK_SENSOR_RMW *Ops; uint16_t Count; } MTK_SENSOR_RMW_TABLE;', '']
    for s in sensors:
        c = [h[0], *banner, '', '#include "MtkSensorTables.h"', '']
        u = s.unit
        P = s.prefix
        up = P.upper()
        fmt = s.fmt
        ab, db = fmt['addr_bits'], fmt['data_bits']
        h.append('/* ---- %s: %s (%s), sensor ID %s ---- */' % (P, s.cfg['dir'], u.rel, s.id_hex))
        h.append('#define %s_SENSOR_ID %su' % (up, s.id_hex))
        h.append('#define %s_I2C_ADDR_BITS %d' % (up, ab))
        h.append('#define %s_I2C_DATA_BITS %d   /* register tables */' % (up, db))
        if P in PAGE_REG:
            pg = PAGE_REG[P]
            n = sum(1 for o in s.sequences[P + 'Init']['ops'] if o['k'] == 'W' and o['a'] == pg)
            if n < 3:
                raise GenError('%s: init table writes page register 0x%02x only %d times' % (P, pg, n))
            h.append('#define %s_PAGE_REG 0x%02Xu   /* page select; tables contain their own page writes */'
                     % (up, pg))
        for i, wid in enumerate(s.write_ids):
            h.append('#define %s_I2C_WRITE_ID_%d 0x%02Xu   /* 7-bit 0x%02X */' % (up, i, wid, wid >> 1))
        c.append('/* ======== %s: %s (%s) ======== */' % (P, s.cfg['dir'], u.rel))
        c.append('/* %d-bit register address, %d-bit data. */' % (ab, db))
        c.append('')
        for name in s.order:
            seq = s.sequences[name]
            segs = segments(seq['ops'])
            nreg = 0
            nrmw = 0
            seq['steps'] = []
            for seg in segs:
                if seg['kind'] == 'reg':
                    tname = name if nreg == 0 else '%sPost%s' % (name, '' if nreg == 1 else nreg)
                    nreg += 1
                    seq['steps'].append({'table': tname})
                    lines = ['/*', ' * %s: %s' % (tname, seq['desc'])]
                    if seq['assumptions']:
                        lines.append(' *   with %s' % ', '.join('%s = %s' % kv for kv in seq['assumptions'].items()))
                    for st, lo, hi, nw, nd in origin(seg['ops']):
                        chain = ' -> '.join(x + ('()' if not x.endswith(']') else '') for x in st)
                        lines.append(' *   %s  %s:%d-%d  (%d writes%s)' % (chain, os_name(u.rel), lo, hi, nw,
                                                                       ', %d delays' % nd if nd else ''))
                    if len(segs) > 1:
                        lines.append(' *   step %d of %d of %s; see sensors.json sequences' %
                                     (segs.index(seg) + 1, len(segs), name))
                    lines.append(' */')
                    c += lines
                    c.append('const MTK_SENSOR_REG %s[] = {' % tname)
                    for o in seg['ops']:
                        if o['k'] == 'W':
                            if o['a'] == 0xFFFF:
                                raise GenError('register 0xFFFF collides with the delay marker')
                            if o['a'] >= (1 << ab) or o['v'] >= (1 << db):
                                raise GenError('%s: %s value out of width: 0x%x 0x%x' % (P, tname, o['a'], o['v']))
                            if o.get('call') == 'write_cmos_sensor' and fmt['write_cmos_sensor_data_bits'] != db:
                                raise GenError('%s: %s uses a %d-bit data write' % (P, tname,
                                                                                    fmt['write_cmos_sensor_data_bits']))
                            c.append('\t{ %s, %s }, /* %d */' % (hexa(o['a'], ab), hexa(o['v'], db), o['line']))
                        else:
                            c.append('\t{ MTK_SENSOR_REG_DELAY, %d }, /* %d: %s */' % (o['ms'], o['line'], o['raw']))
                    c.append('};')
                    n = len(seg['ops'])
                    c.append('const MTK_SENSOR_TABLE %sTable = { %s, %du };' % (tname, tname, n))
                    c.append('')
                    h.append('extern const MTK_SENSOR_REG %s[%d];' % (tname, n))
                    h.append('extern const MTK_SENSOR_TABLE %sTable;' % tname)
                    wops = [o for o in seg['ops'] if o['k'] == 'W']
                    index[tname] = {
                        'sensor': P, 'kind': 'registers', 'count': n, 'writes': len(wops),
                        'delays': [o['ms'] for o in seg['ops'] if o['k'] == 'D'],
                        'sequence': name, 'description': seq['desc'],
                        'origin': [{'chain': list(st), 'file': u.rel, 'lines': [lo, hi], 'writes': nw, 'delays': nd}
                                   for st, lo, hi, nw, nd in origin(seg['ops'])],
                        'first': dict(pair=[wops[0]['a'], wops[0]['v']], **src_ref(u, wops[0])) if wops else None,
                        'last': dict(pair=[wops[-1]['a'], wops[-1]['v']], **src_ref(u, wops[-1])) if wops else None,
                    }
                elif seg['kind'] == 'rmw':
                    tname = '%sRmw%s' % (name, '' if nrmw == 0 else nrmw + 1)
                    nrmw += 1
                    seq['steps'].append({'rmw': tname})
                    c.append('/*')
                    c.append(' * %s: read-modify-write step of %s (%s)' % (tname, name, seq['desc']))
                    for st, lo, hi, nw, nd in origin(seg['ops']):
                        c.append(' *   %s  %s:%d-%d' % (' -> '.join(x + '()' for x in st), os_name(u.rel), lo, hi))
                    c.append(' */')
                    c.append('const MTK_SENSOR_RMW %s[] = {' % tname)
                    for o in seg['ops']:
                        c.append('\t{ %s, 0x%02X, 0x%02X }, /* %d: %s */' % (hexa(o['a'], ab), o['and'], o['or'],
                                                                          o['line'], o['text']))
                    c.append('};')
                    n = len(seg['ops'])
                    c.append('const MTK_SENSOR_RMW_TABLE %sTable = { %s, %du };' % (tname, tname, n))
                    c.append('')
                    h.append('extern const MTK_SENSOR_RMW %s[%d];' % (tname, n))
                    h.append('extern const MTK_SENSOR_RMW_TABLE %sTable;' % tname)
                    index[tname] = {'sensor': P, 'kind': 'rmw', 'count': n, 'sequence': name,
                                    'description': seq['desc'],
                                    'ops': [op_json(u, o) for o in seg['ops']]}
                else:
                    o = seg['ops'][0]
                    seq['steps'].append({'procedural': o['text'], 'file': u.rel, 'line': o['line'],
                                         'chain': o['stack']})
                    c.append('/* %s: procedural step %s at %s:%d (%s) - not tabulated, see control.c */'
                             % (name, o['text'], os_name(u.rel), o['line'], ' -> '.join(o['stack'])))
                    c.append('')
        sources[f'{P.lower()}_tables.c'] = '\n'.join(c)
        h.append('')
    h += ['#endif /* MTK_SENSOR_TABLES_H */', '']
    return '\n'.join(h), sources, index


def os_name(r):
    return r.split('/')[-1]


# -------------------------------------------------------------- params ----

def enum_name(unit, text, value):
    return {'symbol': text, 'value': value}


def info_val(s, key):
    v = s.env0.get('imgsensor_info.' + key)
    return None if v is UNK else v


def sensor_json(s, index):
    u = s.unit
    P = s.prefix
    info = u.struct_init('imgsensor_info')

    def sym(key):
        node = info.get(key)
        return node[2] if node else None

    def ival(key):
        return info_val(s, key)

    fmt_sym = sym('sensor_output_dataformat')
    lanes_sym = sym('mipi_lane_num')
    crop = crop_map(u)
    winsize = u.struct_init('imgsensor_winsize_info') if 'imgsensor_winsize_info' in u.inits else []
    wfields = ['full_w', 'full_h', 'x0_offset', 'y0_offset', 'w0_size', 'h0_size', 'scale_w', 'scale_h',
               'x1_offset', 'y1_offset', 'w1_size', 'h1_size', 'x2_tg_offset', 'y2_tg_offset', 'w2_tg_size',
               'h2_tg_size']
    modes = []
    for m in s.modes:
        k = m['info_key']
        d = {'name': m['name'], 'scenario': m['scenario'], 'info_struct': 'imgsensor_info.%s' % k,
             'entry_function': m['entry'] + '()', 'control_line': m['control_line']}
        for f in ('grabwindow_width', 'grabwindow_height', 'startx', 'starty', 'pclk', 'linelength',
                  'framelength', 'mipi_pixel_rate', 'max_framerate', 'mipi_data_lp2hs_settle_dc'):
            v = ival('%s.%s' % (k, f))
            if ('%s' % f) not in (info.get(k) or {}):
                d[f] = None
                d.setdefault('not_initialised', []).append(f)
            else:
                d[f] = v
        if d['pclk'] and d['linelength'] and d['framelength']:
            d['fps_from_pclk'] = round(d['pclk'] / (d['linelength'] * d['framelength']), 3)
        if d['max_framerate'] is not None:
            d['max_framerate_fps'] = d['max_framerate'] / 10
        scen = m['scenario'] if m['info_key'] != 'cap1' else 'MSDK_SCENARIO_ID_CAMERA_CAPTURE_JPEG'
        wi = crop.get(scen, crop.get('default'))
        if wi is not None and wi < len(winsize):
            vals = [evaluate(x[1], ConstCtx(u.const_lookup)) for x in winsize[wi]]
            d['winsize_info'] = dict(index=wi, **dict(zip(wfields, vals)))
        d['register_sequence'] = s.sequences[m['seq']]['steps']
        if m['assumed']:
            d['assumed_state'] = m['assumed']
        d['runtime_state_after_entry'] = m['state']
        modes.append(d)
    # id read
    idf = 'return_sensor_id' if 'return_sensor_id' in u.funcs else 'get_imgsensor_id'
    id_regs = []
    for fn in ('return_sensor_id', 'get_imgsensor_id', 'open'):
        if fn in u.funcs:
            txt = ' '.join(t.v for t in u.funcs[fn].body_toks)
            id_regs += [x for x in re.findall(r'read_cmos_sensor \( (0x[0-9a-fA-F]+) \)', txt)]
    id_regs = sorted(set(id_regs), key=lambda x: int(x, 16))
    wid = s.write_ids
    seqs = {}
    for name in s.order:
        seq = s.sequences[name]
        seqs[name] = {'description': seq['desc'], 'steps': seq['steps']}
        if seq['assumptions']:
            seqs[name]['assumed_state'] = seq['assumptions']
    # RMW resolution assuming read-back of the last written value
    for m in s.modes:
        seq = s.sequences[m['seq']]
        shadow = {}
        for o in [x for x in s.sequences[P + 'Init']['ops'] if x['k'] == 'W'] + seq['ops']:
            if o['k'] == 'W':
                shadow[o['a']] = o['v']
            elif o['k'] == 'RMW':
                prev = shadow.get(o['a'])
                res = None if prev is None else (prev & o['and']) | o['or']
                seqs[m['seq']].setdefault('rmw_if_readback_equals_last_write', []).append({
                    'address': '0x%04X' % o['a'], 'last_written': None if prev is None else '0x%02X' % prev,
                    'result': None if res is None else '0x%02X' % res,
                    'changes_value': None if prev is None else res != prev})
                if res is not None:
                    shadow[o['a']] = res
    mirror_default = s.env0.get('imgsensor.mirror')
    mirror_cases = None
    if 'set_mirror_flip' in u.funcs:
        mirror_cases = s.run_variants('set_mirror_flip', [(n, [u.const_lookup(n)]) for n in
                                                          ('IMAGE_NORMAL', 'IMAGE_H_MIRROR', 'IMAGE_V_MIRROR',
                                                           'IMAGE_HV_MIRROR')])
    tp = None
    if 'set_test_pattern_mode' in u.funcs:
        f = u.funcs['set_test_pattern_mode']
        nparams = len(f.params)
        sig = ' '.join(u.lines[f.name_line - 1:f.name_line + 1])
        vals = [1, 0] if re.search(r'\(\s*kal_bool\b', sig) else [0, 1, 2, 5]
        tp = s.run_variants('set_test_pattern_mode', [('%s=%d' % (f.params[0], v), [v] + [UNK] * (nparams - 1))
                                                      for v in vals])
    drv_name_macro = 'SENSOR_DRVNAME_%s' % s.cfg['dir'].upper()
    j = {
        'name': s.cfg['dir'],
        'table_prefix': P,
        'driver_file': u.rel,
        'headers': s.headers,
        'driver_name_macro': drv_name_macro,
        'board': {'slot': s.cfg['slot'], 'i2c_bus': s.cfg['bus'], 'enabled': s.cfg['enabled'],
                  'slot_enable_list': BOARD_ENABLE.get(s.cfg['slot'])},
        'sensor_id': {'constant': sym('sensor_id'), 'value': s.sensor_id, 'hex': s.id_hex},
        'id_read': {'function': idf + '()', 'registers_read': id_regs,
                    'writes_inside_open_probe_loop': s.probe_effects,
                    'formula': NOTES[P]['id_formula'],
                    'lines': {fn: '%d-%d' % (u.funcs[fn].start_line, u.funcs[fn].end_line)
                              for fn in ('return_sensor_id', 'get_imgsensor_id') if fn in u.funcs}},
        'i2c': {
            'write_ids_8bit': ['0x%02X' % x for x in wid],
            'addresses_7bit': ['0x%02X' % (x >> 1) for x in wid],
            'probe_order': 'i2c_addr_table order, terminated by 0xff',
            'address_bits': s.fmt['addr_bits'], 'data_bits': s.fmt['data_bits'],
            'helpers': s.i2c,
            'page_register': ('0x%02X' % PAGE_REG[P]) if P in PAGE_REG else None,
            'i2c_speed_khz': {'imgsensor_info.i2c_speed': ival('i2c_speed'),
                              'IMGSENSOR_I2C_SPEED (iWriteRegI2C/iReadRegI2C)': s.default_speed},
        },
        'mclk_mhz': ival('mclk'),
        'isp_driving_current': {'symbol': sym('isp_driving_current'), 'value': ival('isp_driving_current'),
                                'meaning': 'MCLK pad drive strength (pinctrl cam<idx>_mclk_<2/4/6/8>mA)'},
        'sensor_interface_type': sym('sensor_interface_type'),
        'mipi_sensor_type': {'symbol': sym('mipi_sensor_type'), 'value': ival('mipi_sensor_type')},
        'mipi_lane_num': {'symbol': lanes_sym, 'lanes': ival('mipi_lane_num') + 1},
        'mipi_settle_delay_mode': {'symbol': sym('mipi_settle_delay_mode'), 'value': ival('mipi_settle_delay_mode'),
                                   'meaning': '0 = MIPI_SETTLEDELAY_AUTO, 1 = MIPI_SETTLEDELAY_MANUAL '
                                              '(per-mode mipi_data_lp2hs_settle_dc used)'},
        'output_format': {'symbol': fmt_sym, 'value': ival('sensor_output_dataformat'),
                          'first_pixel': BAYER.get(fmt_sym, (None, None))[0],
                          'bayer_order': BAYER.get(fmt_sym, (None, None))[1]},
        'raw_bits': 10,
        'raw_bits_basis': 'not stated by the driver; SENSOR_OUTPUT_FORMAT_RAW_* (not RAW8_*/RAW12_*) is '
                          'the MediaTek 10-bit Bayer format',
        'limits': {k: ival(k) for k in ('margin', 'min_shutter', 'max_frame_length', 'min_gain', 'max_gain',
                                        'min_gain_iso', 'gain_step', 'gain_type', 'exp_step')
                   if ('imgsensor_info.' + k) in s.env0},
        'frame_delays': {k: ival(k) for k in ('ae_shut_delay_frame', 'ae_sensor_gain_delay_frame',
                                              'ae_ispGain_delay_frame', 'frame_time_delay_frame',
                                              'pre_delay_frame', 'cap_delay_frame', 'video_delay_frame',
                                              'hs_video_delay_frame', 'slim_video_delay_frame',
                                              'custom1_delay_frame', 'sensor_mode_num', 'ihdr_support')
                         if ('imgsensor_info.' + k) in s.env0},
        'gain_format': NOTES[P]['gain_format'],
        'shutter_format': NOTES[P]['shutter_format'],
        'mirror_flip': {'default_imgsensor_mirror': {0: 'IMAGE_NORMAL', 1: 'IMAGE_H_MIRROR', 2: 'IMAGE_V_MIRROR',
                                                     3: 'IMAGE_HV_MIRROR'}.get(mirror_default, mirror_default),
                        'behaviour': NOTES[P]['mirror'],
                        'set_mirror_flip_cases': mirror_cases},
        'test_pattern': tp,
        'streaming': s.stream_kind,
        'modes': modes,
        'sequences': seqs,
        'tables': sorted([k for k, v in index.items() if v['sensor'] == P]),
        'notes': NOTES[P]['other'] + sorted(set(s.notes)),
    }
    return j


# ------------------------------------------------------------- quoting ----

def quote_block(lines_out, title, path_rel, start, lines, encoding):
    lines_out.append('/* ---- %s: %s lines %d-%d%s ---- */' % (
        title, path_rel, start, start + len(lines) - 1,
        ' (source is %s, shown as UTF-8)' % encoding if encoding != 'utf-8' else ''))
    lines_out.append('#if 0')
    lines_out += [ln.rstrip('\r') for ln in lines]
    lines_out.append('#endif')
    lines_out.append('')


def find_status(unit, name):
    """Why a function is not in the built unit."""
    pat = re.compile(r'^\s*(static\s+)?[\w\s\*]*\b%s\s*\(' % re.escape(name), re.M)
    stripped = strip_comments(unit.text)
    m = pat.search(stripped)
    if m:
        return 'defined at line %d but compiled out by the preprocessor' % (stripped[:m.start()].count('\n') + 1)
    m = re.search(r'\b%s\s*\(' % re.escape(name), unit.text)
    if m and re.search(r'(static\s+\w+\s+|^\s*\*?\s*)%s\s*\(' % re.escape(name), unit.text, re.M):
        return 'only inside a comment (line %d)' % (unit.text[:m.start()].count('\n') + 1)
    return 'not present'


def emit_control(sensors, meta):
    out = ['/* SPDX-License-Identifier: GPL-2.0-only */  /* derived from GPL sources */',
           '/*',
           ' * control.c - VERBATIM quotes of the sensor control code of the T70 Pro',
           ' * imgsensor drivers (shutter, gain, frame length, frame rate, streaming,',
           ' * sensor ID, mirror/flip, test pattern), for porting.  GENERATED by',
           ' * gen/gen_sensor_tables.py from %s branch %s, commit %s.' % (REPO, REPO_BRANCH, meta['commit']),
           ' *',
           ' * Every block is the original source text, unchanged, inside #if 0 so this',
           ' * file compiles to nothing; the comment before a block gives the file and',
           ' * the line range (line N of a block is start + N - 1).  Preprocessor',
           ' * conditionals inside a block are as in the source: see the "build" notes',
           ' * for which side the stock build compiles.  Macros the quoted code uses',
           ' * are quoted after the functions.',
           ' */', '']
    for s in sensors:
        u = s.unit
        out.append('/* ================================================================ */')
        out.append('/* %s: %s (%s) */' % (s.prefix, s.cfg['dir'], u.rel))
        conds = [c for c in s.pp.conditionals if c[0] == os_name(u.rel)]
        if conds:
            out.append('/* build: conditionals of %s as the stock build evaluates them:' % os_name(u.rel))
            for f, ln, d, v in conds:
                out.append(' *   line %d: %s -> %s' % (ln, d.replace('*/', '* /'), 'compiled' if v else 'not compiled'))
            out.append(' */')
        out.append('')
        missing = []
        used = set()
        for name in QUOTE_FUNCS:
            names = [n for n in u.funcs if n.endswith('table_write_cmos_sensor')] if name.startswith('*') else [name]
            for n in names:
                if n not in u.funcs:
                    if n not in OPTIONAL_FUNCS:
                        missing.append((n, find_status(u, n)))
                    continue
                f = u.funcs[n]
                quote_block(out, '%s()' % n, u.rel, f.start_line, u.lines[f.start_line - 1:f.end_line], u.encoding)
                used |= {t.v for t in f.body_toks if t.k == 'id'}
                used |= {t.v for t in u.toks if f.start_line <= t.line <= f.end_line and t.k == 'id'}
        # feature_control streaming cases
        fc = u.funcs.get('feature_control')
        if fc is not None:
            for case in ('SENSOR_FEATURE_SET_STREAMING_SUSPEND', 'SENSOR_FEATURE_SET_STREAMING_RESUME'):
                for i in range(fc.start_line - 1, fc.end_line):
                    if re.search(r'\bcase\s+%s\b' % case, u.lines[i]):
                        j = i + 1
                        while j < fc.end_line and not re.search(r'^\s*break\s*;', u.lines[j]):
                            j += 1
                        quote_block(out, 'feature_control() case %s' % case, u.rel, i + 1,
                                    u.lines[i:j + 1], u.encoding)
                        used |= set(re.findall(r'[A-Za-z_]\w*', ' '.join(u.lines[i:j + 1])))
                        break
        # statics and macros used by the quoted code
        for name in sorted(used):
            if name in u.statics:
                for i, ln in enumerate(u.lines):
                    if re.match(r'^\s*static\s+[\w\s]+\b%s\b\s*(=[^;]*)?;' % re.escape(name), ln):
                        quote_block(out, 'static %s' % name, u.rel, i + 1, [ln], u.encoding)
                        break
        for name, (body, line, decl, endline) in sorted(u.inits.items(), key=lambda kv: kv[1][2][0].line):
            if 'gain' in name.lower():
                start = decl[0].line if decl else line
                quote_block(out, 'gain table %s' % name, u.rel, start, u.lines[start - 1:endline + 1]
                            if u.lines[endline].strip() == ';' else u.lines[start - 1:endline], u.encoding)
        macro_quotes = []
        for name in sorted(used):
            mac = s.pp.macros.get(name)
            if mac is None or mac.where == 'build':
                continue
            fname, ln = mac.where.rsplit(':', 1)
            ln = int(ln)
            if fname in [os_name(x) for x in [u.rel] + s.headers]:
                path = V11 / s.cfg['dir'] / fname
                text, enc = read_source(path)
                lines = text.split('\n')
                end = ln
                while lines[end - 1].rstrip().endswith('\\'):
                    end += 1
                macro_quotes.append((name, rel(path), ln, lines[ln - 1:end], enc))
            elif fname in ('kd_imgsensor_define.h', 'kd_imgsensor.h'):
                path = INC / fname
                text, enc = read_source(path)
                lines = text.split('\n')
                macro_quotes.append((name, rel(path), ln, lines[ln - 1:ln], enc))
        for name, p, ln, lines, enc in macro_quotes:
            if name.startswith(('LOG_', 'PFX', 'cam_pr', 'pr_')):
                continue
            quote_block(out, '#define %s' % name, p, ln, lines, enc)
        if s.cfg.get('otp'):
            path = V11 / s.cfg['dir'] / s.cfg['otp']
            text, enc = read_source(path)
            lines = text.split('\n')
            if lines and lines[-1] == '':
                lines = lines[:-1]
            quote_block(out, '%s (whole file: OTP read/apply run by open())' % s.cfg['otp'], rel(path), 1,
                        lines, enc)
        if missing:
            out.append('/* %s: functions not quoted:' % s.prefix)
            for n, why in missing:
                out.append(' *   %s(): %s' % (n, why))
            out.append(' */')
            out.append('')
    return '\n'.join(out) + '\n'


# ------------------------------------------------------ power sequences ----

def power_sequences(defines, sensors_enabled):
    pp = new_pp(defines)
    heads = [INC / 'kd_camera_typedef.h', INC / 'kd_imgsensor_define.h', INC / 'kd_imgsensor.h',
             V11 / 'imgsensor_hw.h', V11 / 'camera_hw/imgsensor_cfg_table.h']
    u = Unit(V11 / 'imgsensor_pwr_seq.c', rel(V11 / 'imgsensor_pwr_seq.c'), pp, heads)
    seq = u.struct_init('sensor_power_sequence')
    cl = ConstCtx(u.const_lookup)
    res = []
    for ent in seq:
        if not isinstance(ent, list) or len(ent) < 2 or not isinstance(ent[0], tuple):
            continue    # {NULL} terminator
        name_node = ent[0]
        drv = evaluate(name_node[1], cl)
        steps = []
        for row in ent[1]:
            pin_t, st_t, dl_t = row[0], row[1], row[2]
            steps.append({
                'pin': pin_t[2], 'pin_enum': u.macro_chain(pin_t[2])[-1], 'pin_value': evaluate(pin_t[1], cl),
                'state': st_t[2], 'state_enum': u.macro_chain(st_t[2])[-1], 'state_value': evaluate(st_t[1], cl),
                'delay_ms': evaluate(dl_t[1], cl), 'line': pin_t[3]})
        res.append({'sensor': drv, 'macro': name_node[2], 'line': name_node[3], 'power_on': steps,
                    'power_off': [{'pin': x['pin'], 'state': 'IMGSENSOR_HW_PIN_STATE_LEVEL_0', 'delay_ms': x['delay_ms']}
                                  for x in reversed(steps)],
                    'enabled_on_board': drv in sensors_enabled})
    # pin wiring of the slots
    cu = Unit(V11 / 'camera_hw/imgsensor_cfg_table.c', rel(V11 / 'camera_hw/imgsensor_cfg_table.c'),
              new_pp(defines), [INC / 'kd_imgsensor_define.h', INC / 'kd_imgsensor.h', V11 / 'imgsensor_hw.h',
                                V11 / 'camera_hw/imgsensor_cfg_table.h'])
    cfgs = {}
    for tab in ('imgsensor_custom_config', 'imgsensor_mt8781_config'):
        rows = cu.struct_init(tab)
        slots = []
        for r in rows:
            if len(r) < 3:
                continue
            slots.append({'sensor_idx': r[0][2], 'i2c_dev': r[1][2],
                          'pins': [{'pin': p[0][2], 'hw': p[1][2]} for p in r[2] if p[0][2] != 'IMGSENSOR_HW_PIN_NONE']})
        cfgs[tab] = slots
    hw = read_source(V11 / 'imgsensor_hw.c')[0]
    prj = re.search(r'imgsensor_prj_names\[\]\s*=\s*\{\s*"([^"]+)"', hw).group(1)
    return res, cfgs, prj


# --------------------------------------------------------- DT (optional) ----

DT_PATH = ROOT.parent / 'effective.dts'    # decompiled board DT, if present
SLOT_CAM = {'MAIN (cam0)': 0, 'SUB (cam1)': 1, 'MAIN2 (cam2)': 2}
GPIO_STATE = {'IMGSENSOR_HW_PIN_PDN': 'pnd%d', 'IMGSENSOR_HW_PIN_RST': 'rst%d',
              'IMGSENSOR_HW_PIN_AVDD': 'ldo_vcama_%d', 'IMGSENSOR_HW_PIN_AFVDD': 'ldo_vcamafvdd_%d',
              'IMGSENSOR_HW_PIN_DVDD': 'ldo_vcamd_%d', 'IMGSENSOR_HW_PIN_DOVDD': 'ldo_vcamio_%d'}
DRIVE = {0: '2mA', 1: '4mA', 2: '6mA', 3: '8mA'}


def read_dt():
    """pinctrl-names and camN_enable_sensor of the "mediatek,imgsensor" node."""
    if not DT_PATH.exists():
        return None
    text = DT_PATH.read_text(errors='replace')
    m = re.search(r'\n(\t+)[\w@,-]+ \{\n((?:\1\t.*\n)*?\1\tcompatible = "mediatek,imgsensor";\n(?:\1\t.*\n)*?)\1\};', text)
    if not m:
        raise GenError('%s: no mediatek,imgsensor node' % DT_PATH)
    body = m.group(2)
    names = re.findall(r'"([^"]+)"', re.search(r'pinctrl-names = (.*);', body).group(1))
    enable = {int(a): b for a, b in re.findall(r'cam(\d+)_enable_sensor = "([^"]*)";', body)}
    return {'file': str(DT_PATH), 'pinctrl_names': names, 'enable': enable}


def annotate_dt(pseq, dt, sensors):
    """Pinctrl state each power step selects in its board slot, and whether
    the board DT has it."""
    if dt is None:
        return
    for slot, idx in SLOT_CAM.items():
        if dt['enable'].get(idx) != BOARD_ENABLE[slot]:
            raise GenError('DT cam%d_enable_sensor %r differs from %r' % (idx, dt['enable'].get(idx),
                                                                         BOARD_ENABLE[slot]))
    drive = {s.cfg['dir']: s.env0['imgsensor_info.isp_driving_current'] for s in sensors}
    for ent in pseq:
        slots = [sl for sl, lst in BOARD_ENABLE.items() if ent['sensor'] in lst.split()]
        ent['dt_pinctrl'] = {}
        for sl in slots:
            idx = SLOT_CAM[sl]
            rows = []
            for st in ent['power_on']:
                hi = st['state_value'] > 0
                if st['pin_enum'] == 'IMGSENSOR_HW_PIN_MCLK':
                    nm = 'cam%d_mclk_%s' % (idx, ('4mA' if hi else 'off'))
                    alt = 'cam%d_mclk_%s' % (idx, DRIVE[drive[ent['sensor']]]) if hi else None
                else:
                    nm = 'cam%d_%s' % (idx, GPIO_STATE[st['pin_enum']] % int(hi))
                    alt = None
                row = {'pin': st['pin'], 'pinctrl_state': nm, 'in_dt': nm in dt['pinctrl_names']}
                if alt:
                    row['if_hal_sets_isp_driving_current'] = {'pinctrl_state': alt, 'in_dt': alt in dt['pinctrl_names']}
                rows.append(row)
            ent['dt_pinctrl'][sl] = rows
        missing = sorted({r['pinctrl_state'] for rows in ent['dt_pinctrl'].values() for r in rows if not r['in_dt']})
        if missing:
            ent['dt_pinctrl_missing'] = missing


# ---------------------------------------------------------------- main ----

def main():
    meta = {'commit': 'unknown'}
    try:
        meta['commit'] = (ROOT / 'src/COMMIT').read_text().strip()
    except OSError:
        pass
    defines, sensor_list = build_defines()
    OUT.mkdir(exist_ok=True)
    sensors = []
    for cfg in SENSORS:
        if cfg['dir'] not in sensor_list:
            raise GenError('%s is not in the t70pro sensor list' % cfg['dir'])
        s = Sensor(cfg, defines)
        u = s.unit
        s.sensor_id = s.env0['imgsensor_info.sensor_id']
        s.id_hex = '0x%04X' % s.sensor_id if s.sensor_id < 0x10000 else '0x%06X' % s.sensor_id
        s.write_ids = [x for x in s.env0['imgsensor_info.i2c_addr_table'] if x != 0xff]
        s.i2c = i2c_format(u)
        w = s.i2c['write_cmos_sensor']
        r = s.i2c['read_cmos_sensor']
        tw = [v for k, v in s.i2c.items() if k.endswith('table_write_cmos_sensor')]
        ab = 8 * r['addr_bytes']
        db = 8 * (tw[0]['bytes_per_register'] - r['addr_bytes']) if tw else 8 * (w['bytes'] - r['addr_bytes'])
        s.fmt = {'addr_bits': ab, 'data_bits': db, 'write_cmos_sensor_data_bits': 8 * (w['bytes'] - r['addr_bytes'])}
        ipp = new_pp(defines)
        ipp.process(read_source(V11 / 'imgsensor_i2c.h')[0], 'imgsensor_i2c.h')
        s.default_speed = int(ipp.macros['IMGSENSOR_I2C_SPEED'].body)
        s.run()
        sensors.append(s)
    hdr, sources, index = emit_tables(sensors, meta)
    (OUT / 'MtkSensorTables.h').write_text(hdr)
    for filename, source in sources.items():
        (OUT / filename).write_text(source)
    (OUT / 'MtkSensorTables.c').unlink(missing_ok=True)
    sj = {
        'generated_by': 'gen/gen_sensor_tables.py',
        'source': {'repo': REPO, 'branch': REPO_BRANCH, 'commit': meta['commit'],
                   'files': sorted({s.unit.rel for s in sensors} | {h for s in sensors for h in s.headers})},
        'build': {'module': 'imgsensor_isp6s.ko (src/BUILD.bazel define_mgk_ddk_ko)',
                  'local_defines': defines, 't70pro_sensor_list': sensor_list,
                  'conditionals': [{'file': f, 'line': ln, 'directive': d, 'compiled': v}
                                   for s in sensors for (f, ln, d, v) in s.pp.conditionals
                                   if f == os_name(s.unit.rel) or f in [os_name(h) for h in s.headers]]},
        'conventions': {
            'table_entry': '{Address, Value}; {MTK_SENSOR_REG_DELAY (0xFFFF), ms} = sleep',
            'scenarios': 'MediaTek MSDK_SCENARIO_ID_* -> table suffix: CAMERA_PREVIEW=Preview, '
                         'CAMERA_CAPTURE_JPEG=Capture, VIDEO_PREVIEW=NormalVideo, HIGH_SPEED_VIDEO=HsVideo, '
                         'SLIM_VIDEO=SlimVideo, CUSTOMn=Customn; CaptureNNfps = capture() with '
                         'imgsensor.current_fps == imgsensor_info.cap1.max_framerate',
            'state': 'mode sequences start from the driver state right after open() '
                     '(imgsensor.mirror = IMAGE_NORMAL, current_fps = pre.max_framerate unless stated)',
            'gain_units': 'gain arguments are in MediaTek units, BASEGAIN 0x40 = 1x',
            'shutter_units': 'shutter/frame length arguments are in lines (line_length pixels at pclk)',
            'max_framerate': 'fps * 10',
            'bayer': 'output_format first pixel: RAW_B=BGGR, RAW_Gb=GBRG, RAW_Gr=GRBG, RAW_R=RGGB',
            'i2c_address': 'every transfer uses i2c_msg.addr = i2c_write_id >> 1 (imgsensor_i2c.c); the '
                           'address of the DT i2c client node is not used for transfers',
            'probe_order': 'imgsensor_set_driver() tries the drivers of gimgsensor_sensor_list in list order '
                           '(ov13b10main, ov13855, ov8856, ov08d10, gc6153, gc05a2f, gc030a), skipping those not '
                           'in the slot enable list; the first whose ID check passes wins',
        },
        'tables': index,
        'sensors': [sensor_json(s, index) for s in sensors],
    }
    (OUT / 'sensors.json').write_text(json.dumps(sj, indent=1, default=lambda o: sorted(o) if isinstance(o, set) else str(o)) + '\n')
    (OUT / 'control.c').write_text(emit_control(sensors, meta))
    enabled = [s.cfg['dir'] for s in sensors if s.cfg['enabled']]
    pseq, cfgs, prj = power_sequences(defines, enabled)
    dt = read_dt()
    annotate_dt(pseq, dt, sensors)
    pj = {
        'generated_by': 'gen/gen_sensor_tables.py',
        'source': {'repo': REPO, 'branch': REPO_BRANCH, 'commit': meta['commit'],
                   'file': rel(V11 / 'imgsensor_pwr_seq.c'),
                   'built_for': 'imgsensor_isp6s.ko: common/v1_1/imgsensor_pwr_seq.c and common/v1_1/camera_hw/* '
                                '(src/BUILD.bazel; isp6s/camera_hw is not built)'},
        'semantics': {
            'power_on': 'imgsensor_hw_power(): platform_power_sequence (empty for MT6789: only {NULL}) then '
                        'sensor_power_sequence[<driver name>] in order: set pin to state, then mdelay(delay_ms)',
            'power_off': 'the same list walked backwards; every pin is set to pin_state_off, which is '
                         'IMGSENSOR_HW_PIN_STATE_LEVEL_0 for these 3-field entries, followed by '
                         'mdelay(pin_on_delay) (the on-delay, not pin_off_delay)',
            'gpio_pins': 'PDN, RST, AVDD, DVDD, DOVDD, AFVDD are GPIO-switched lines/supply enables in the '
                         'MAIN, SUB and MAIN2 slots (imgsensor_custom_config: IMGSENSOR_HW_ID_GPIO); '
                         'camera_hw/gpio/gpio.c: any state above LEVEL_0 (Vol_1800, Vol_2800, Vol_1200, '
                         'Vol_High) selects the "1" pinctrl state, LEVEL_0 (Vol_Low) the "0" state: '
                         'cam<idx>_pnd1/_pnd0 (PDN), cam<idx>_rst1/_rst0 (RST), cam<idx>_ldo_vcama_1/_0 (AVDD), '
                         'cam<idx>_ldo_vcamd_1/_0 (DVDD), cam<idx>_ldo_vcamio_1/_0 (DOVDD), '
                         'cam<idx>_ldo_vcamafvdd_1/_0 (AFVDD). The SoC does not set a voltage. A pinctrl state '
                         'missing from the DT is skipped with only a debug message',
            'mclk': 'camera_hw/mclk/mclk.c: SensorMCLK Vol_High selects pinctrl cam<idx>_mclk_<2mA|4mA|6mA|8mA> '
                    'by the slot drive current (default MCLK_STATE_ENABLE = 4mA; the HAL may change it with '
                    'SENSOR_FEATURE_SET_MCLK_DRIVE_CURRENT, state = ISP_DRIVING_xMA + 1); Vol_Low selects '
                    'cam<idx>_mclk_off. This pin entry only muxes/drives the pad: the clock rate and gate (the '
                    'sensor\'s mclk, 24 MHz for all) are set by the HAL through seninf '
                    '(KDSENINFIOC_X_SET_MCLK_PLL -> seninf_clk_set()). The kernel ID probe '
                    '(imgsensor_check_is_alive(): power on, SENSOR_FEATURE_CHECK_SENSOR_ID -> '
                    'get_imgsensor_id(), power off) makes no seninf clock call',
            'enable_list': 'imgsensor_hw_power() refuses sensors not named in the slot enable list '
                           '(DT cam<idx>_enable_sensor)',
            'config_table': 'imgsensor_mt8781_config is used only when the DT has mtk_custom_project = '
                            '"%s"; otherwise imgsensor_custom_config' % prj,
        },
        'board_slots': BOARD_ENABLE,
        'board_dt': None if dt is None else {
            'file': 'effective.dts (dtc of analysis/stock-fdt/effective.dtb)', 'enable_lists_match': True,
            'imgsensor_pinctrl_names': dt['pinctrl_names'],
            'note': 'per-sequence "dt_pinctrl" lists the pinctrl state each step selects in its slot (MCLK at '
                    'the default 4mA drive) and whether this DT defines it; missing states are skipped by '
                    'the driver'},
        'slot_pin_config': cfgs,
        'sequences': pseq,
    }
    (OUT / 'power_sequences.json').write_text(json.dumps(pj, indent=1) + '\n')
    for p in ('MtkSensorTables.h', *sources, 'sensors.json', 'control.c', 'power_sequences.json'):
        b = (OUT / p).read_bytes()
        print('%-22s %6d lines  sha256 %s' % (p, b.count(b'\n'), hashlib.sha256(b).hexdigest()))


if __name__ == '__main__':
    try:
        main()
    except GenError as e:
        print('error: %s' % e, file=sys.stderr)
        sys.exit(1)
