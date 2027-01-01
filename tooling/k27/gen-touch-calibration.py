#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Generate PianoTouch's calibration header from this unit's Ubuntu touchscreen calibration (or the linear-map fallback).

    gen-touch-calibration.py --out HEADER [--name kUnit] [--invert-y env|none|0|1] [--none | CALIBRATION.json]
    gen-touch-calibration.py --numbers FILE CALIBRATION.json

--numbers writes the same checked numbers in the form the running driver takes them (pack; package/PianoTouch/PanelNumbers.h): what the
installer puts on the EFI partition of each tablet out of its own Android (tooling/installer/panel_numbers.py). That file holds the
vendor's numbers like the header, and stays on the tablet. The Y orientation is not in it.

CALIBRATION.json defaults to PIANO_TOUCH_CALIBRATION from the environment or ~/.config/piano/env (the private file that
xiaomipad-8pro-mainline tools/extract-thp-calibration.py makes from the vendor piano_nova_<panel>_thp_config.ini). It is checked
as piano-thp checks it (schema 1, 40 x 60, 10 units per pixel, strictly increasing electrode maps inside their maxima, edge sanity:
src/calibration.cpp and Calibration::validate); a missing or invalid file gives a header without calibration (the kext then uses
its linear map). Its optional "m80p" section, the Focus Pen's numbers of the same vendor file, is checked as piano-thp checks it
(readStylusCalibration and nvt_stylus_core.cpp's validate) and becomes {name}PenCalibration; without a usable one there is no pen, and
the fingers are as they were. The header goes to the ignored out/ tree only: it holds the unit's maps. One status line goes to stderr: the panel
the file belongs to and the first 8 hex digits of its SHA-256, never its arrays.

--invert-y (default env: PIANO_TOUCH_INVERT_Y from the environment or ~/.config/piano/env; none: no override) is this unit's Y
orientation, which neither the panel nor every calibration file gets right (piano's Ubuntu needed a per-device invert_y on a BOE
unit): 1 Y reversed, 0 as the processor gives it. It is written as {name}InvertYOverride (-1: none) with or without a calibration,
and PianoTouch's piano-touch-flip=auto takes it before the file's invert_y and the panel (an explicit piano-touch-flip still wins).
"""
import argparse
import hashlib
import json
import os
import struct
import sys
import zlib
from pathlib import Path

ROWS, COLUMNS, UNITS = 40, 60, 10
PANELS = {26: 'BOE', 4: 'CSOT'}


def configured(name):
    """NAME from the environment (set, even empty, wins), else from ~/.config/piano/env, else None."""
    if name in os.environ:
        return os.environ[name]
    env = Path.home() / '.config/piano/env'
    if env.is_file():
        for line in env.read_text().splitlines():
            line = line.strip()
            if line.startswith('export '):
                line = line[7:].strip()
            if line.startswith(name + '='):
                return line.split('=', 1)[1].strip().strip('"').strip("'")
    return None


def configured_path():
    value = os.environ.get('PIANO_TOUCH_CALIBRATION') or configured('PIANO_TOUCH_CALIBRATION')
    return Path(os.path.expanduser(os.path.expandvars(value))) if value else None


def invert_override(choice):
    """(-1 none, 0, 1) and where it came from, for --invert-y CHOICE; an unreadable PIANO_TOUCH_INVERT_Y counts as none."""
    if choice in ('0', '1'):
        return int(choice), f'--invert-y {choice}'
    if choice == 'none':
        return -1, ''
    value = configured('PIANO_TOUCH_INVERT_Y')
    if value is None or value == '':
        return -1, ''
    value = value.lower()
    if value in ('1', 'true', 'yes'):
        return 1, 'PIANO_TOUCH_INVERT_Y=1'
    if value in ('0', 'false', 'no'):
        return 0, 'PIANO_TOUCH_INVERT_Y=0'
    return -1, f'PIANO_TOUCH_INVERT_Y={value!r} (not 0 or 1, ignored)'



def integer(value, what):
    if type(value) is not int or value < 0 or value > 1000000:
        raise ValueError(f'{what}: not a bounded nonnegative integer')
    return value


def load(path):
    """The checked calibration as a dict, or raises ValueError (the reason, never a value from the maps)."""
    try:
        doc = json.loads(Path(path).read_text())
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as error:
        raise ValueError(f'unreadable ({type(error).__name__})')
    if not isinstance(doc, dict):
        raise ValueError('not a JSON object')
    try:
        if integer(doc['schema'], 'schema') != 1:
            raise ValueError('schema is not 1')
        if integer(doc['rows'], 'rows') != ROWS or integer(doc['columns'], 'columns') != COLUMNS:
            raise ValueError('geometry is not 40 x 60')
        if integer(doc['units_per_pixel'], 'units_per_pixel') != UNITS:
            raise ValueError('units_per_pixel is not 10')
        cal = doc['calibration']
        row_map, column_map = cal['row_map'], cal['column_map']
        if not isinstance(row_map, list) or not isinstance(column_map, list) or len(row_map) != ROWS or len(column_map) != COLUMNS:
            raise ValueError('electrode map lengths differ from the geometry')
        rows = [integer(v, 'row_map') for v in row_map]
        columns = [integer(v, 'column_map') for v in column_map]
        out = {k: integer(cal[k], k) for k in ('row_maximum', 'column_maximum', 'edge_base', 'edge_size', 'edge_gain')}
    except KeyError as error:
        raise ValueError(f'missing {error.args[0]}')
    for name, mapping, maximum in (('row_map', rows, out['row_maximum']), ('column_map', columns, out['column_maximum'])):
        if not 0 < maximum <= 32767:
            raise ValueError(f'{name}: maximum out of range')
        if any(b <= a for a, b in zip(mapping, mapping[1:])):
            raise ValueError(f'{name}: not strictly increasing')
        if any(v * UNITS >= maximum for v in mapping):
            raise ValueError(f'{name}: a position beyond its maximum')
    if out['edge_base'] <= 0 or out['edge_size'] <= 0 or 2 * out['edge_size'] >= min(out['row_maximum'], out['column_maximum']):
        raise ValueError('edge parameters out of range')
    vendor = doc.get('project_vendor_id')
    if vendor is not None:
        integer(vendor, 'project_vendor_id')
    invert = doc.get('invert_y')
    if invert is not None and type(invert) is not bool:
        raise ValueError('invert_y is not a boolean')
    out.update(row_map=rows, column_map=columns, project_vendor_id=-1 if vendor is None else vendor,
               invert_y=-1 if invert is None else int(invert))
    return out


# PenSolver.h PenCalibration, in its order: the key and how many numbers it holds.
PEN_FIELDS = (('coordinate_resolution', 1), ('mapping_40', 40), ('mapping_60', 60), ('coordinate_differences', 6), ('tilt_angles', 6),
              ('calibration_enabled', 1), ('calibration_threshold', 1), ('calibration_rate', 1), ('tip_slope_40', 1), ('tip_slope_60', 1),
              ('edge_40_left', 1), ('edge_40_right', 1), ('edge_60_left', 1), ('edge_60_right', 1), ('edge_limit_40_left', 1),
              ('edge_limit_40_right', 1), ('edge_limit_60_left', 1), ('edge_limit_60_right', 1), ('up_threshold', 1),
              ('ring_threshold', 1), ('kalman_q_min', 1), ('kalman_q_max', 1), ('kalman_lambda_min', 1), ('kalman_lambda_max', 1),
              ('first_lock_dis', 1), ('stable_lock_dis', 1), ('move_lock_dis', 1))


def load_pen(path, section='m80p'):
    """The checked SECTION, "m80p" or "pen" (the Focus Pen Pro, P81c: the vendor file's first profile), None without one, or raises ValueError
    (the reason, never a value)."""
    pen = json.loads(Path(path).read_text()).get(section)
    if pen is None:
        return None
    if not isinstance(pen, dict):
        raise ValueError(f'{section}: not a JSON object')
    out = {}
    for key, count in PEN_FIELDS:
        value = pen.get(key)
        values = value if count > 1 else [value]
        kind = bool if key == 'calibration_enabled' else int
        if not isinstance(values, list) or len(values) != count or any(type(v) is not kind or abs(v) >= 1 << 31 for v in values):
            raise ValueError(f'{section} {key}: not {count} {kind.__name__}')
        out[key] = value
    for key, limit in (('mapping_40', 2136), ('mapping_60', 3200), ('coordinate_differences', None), ('tilt_angles', None)):
        v = out[key]
        if any(b <= a for a, b in zip(v, v[1:])) or v[0] < 0 or (v[-1] >= limit if limit else v[0] != 0):
            raise ValueError(f'{section} {key}: not increasing inside its bounds')
    if out['calibration_threshold'] < 0 or not all(0 < out[k] < 16 for k in ('tip_slope_40', 'tip_slope_60')):
        raise ValueError(f'{section}: a threshold or a slope out of range')
    for key in ('coordinate_resolution', 'calibration_rate', 'up_threshold', 'ring_threshold', 'kalman_q_min', 'kalman_q_max',
                'kalman_lambda_min', 'kalman_lambda_max'):
        if out[key] <= 0:
            raise ValueError(f'{section} {key}: not positive')
    if out['coordinate_resolution'] > 1000:
        raise ValueError(f'{section} coordinate_resolution: out of range')
    return out


NUMBERS_MAGIC, NUMBERS_VERSION = b'PianoTN1', 1


def pack(cal, pen, pro=False):
    """The checked numbers (load, load_pen) as PanelNumbers.h reads them; PRO: PEN is the P81c's. Raises ValueError for a file that does not name its panel."""
    if cal['project_vendor_id'] not in PANELS:
        raise ValueError('project_vendor_id is of no known panel')
    words = [*cal['row_map'], *cal['column_map'], *(cal[k] for k in ('row_maximum', 'column_maximum', 'edge_base', 'edge_size', 'edge_gain'))]
    for key, count in PEN_FIELDS if pen else ():
        words += pen[key] if count > 1 else [int(pen[key])]
    data = struct.pack(f'<{len(words)}i', *words)
    head = NUMBERS_MAGIC + struct.pack('<4I', NUMBERS_VERSION, 24 + len(data) + 4, cal['project_vendor_id'], 0 if not pen else 2 if pro else 1)
    return head + data + struct.pack('<I', zlib.crc32(head + data))


def pen_lines(pen, name):
    def literal(value):
        return ('{' + ', '.join(str(v) for v in value) + '}' if isinstance(value, list) else
                str(value).lower() if isinstance(value, bool) else str(value))
    return [f'constexpr bool {name}PenCalibrationPresent = {"true" if pen else "false"};',
            f'constexpr stylus::PenCalibration {name}PenCalibration = '
            f'{{{", ".join(literal(pen[key]) for key, _ in PEN_FIELDS) if pen else ""}}};']


def header(cal, sha, name, source, invert=-1, pen=None):
    lines = ['// Generated by tooling/k27/gen-touch-calibration.py: ' + source + '. Never committed (out/ is ignored).',
             '#pragma once', '#include "TouchMatrix.h"', '#include "PenSolver.h"', 'namespace pianotouch {',
             f'constexpr int32_t {name}InvertYOverride = {invert};']
    if cal is None:
        lines += [f'constexpr bool {name}CalibrationPresent = false;', f'constexpr char {name}CalibrationSha[] = "none";',
                  f'constexpr Calibration {name}Calibration = {{}};']
    else:
        rows = ', '.join(str(v) for v in cal['row_map'])
        columns = ', '.join(str(v) for v in cal['column_map'])
        lines += [f'constexpr bool {name}CalibrationPresent = true;', f'constexpr char {name}CalibrationSha[] = "{sha}";',
                  f'constexpr Calibration {name}Calibration = {{true, {{{rows}}}, {{{columns}}}, {cal["row_maximum"]}, '
                  f'{cal["column_maximum"]}, {cal["edge_base"]}, {cal["edge_size"]}, {cal["edge_gain"]}, '
                  f'{cal["project_vendor_id"]}, {cal["invert_y"]}}};']
    lines += pen_lines(pen, name)
    lines += ['}  // namespace pianotouch', '']
    return '\n'.join(lines)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    target = parser.add_mutually_exclusive_group(required=True)
    target.add_argument('--out', type=Path)
    target.add_argument('--numbers', type=Path, help='the numbers of CALIBRATION.json for the running driver')
    parser.add_argument('--name', default='kUnit', help='the generated names\' prefix (kUnit: kUnitCalibration, ...)')
    parser.add_argument('--none', action='store_true', help='no calibration (PIANO_TOUCH_CALIBRATION set empty): the linear map')
    parser.add_argument('--invert-y', choices=('env', 'none', '0', '1'), default='env',
                        help="this unit's Y orientation (env: PIANO_TOUCH_INVERT_Y; none: no override)")
    parser.add_argument('calibration', nargs='?', type=Path)
    args = parser.parse_args()
    if args.numbers:
        if not args.calibration:
            parser.error('--numbers needs CALIBRATION.json')
        try:
            cal = load(args.calibration)
            try:
                pen = load_pen(args.calibration)
            except ValueError as error:
                pen = None
                print(f'no pen: {error}', file=sys.stderr)
            data = pack(cal, pen)
        except ValueError as error:
            raise SystemExit(f'gen-touch-calibration: {error}')
        args.numbers.touch(0o600)
        args.numbers.write_bytes(data)
        print(f'numbers: {PANELS[cal["project_vendor_id"]]} panel, fingers{" and pen" if pen else ", no pen"}, {len(data)} bytes', file=sys.stderr)
        return
    path = None if args.none else args.calibration or configured_path()
    cal, sha, pen = None, 'none', None
    if args.none:
        status, source = 'calibration: none (PIANO_TOUCH_CALIBRATION empty): linear map', 'no calibration (linear map)'
    elif path is None:
        status, source = 'calibration: none (PIANO_TOUCH_CALIBRATION not set): linear map', 'no calibration (linear map)'
    elif not path.is_file():
        status, source = 'calibration: none (PIANO_TOUCH_CALIBRATION names no file): linear map', 'no calibration (linear map)'
    else:
        sha = hashlib.sha256(path.read_bytes()).hexdigest()[:8]
        try:
            cal = load(path)
            panel = PANELS.get(cal['project_vendor_id'], 'unknown' if cal['project_vendor_id'] >= 0 else 'not recorded')
            status = (f'calibration: unit file (panel {panel}, sha256 {sha}), electrode maps, edge {cal["edge_size"] // UNITS} px'
                      + ('' if cal['invert_y'] < 0 else f', invert_y {bool(cal["invert_y"])}'))
            source = f'the unit\'s calibration (sha256 {sha}...)'
        except ValueError as error:
            status = f'calibration: INVALID unit file (sha256 {sha}): {error}: linear map'
            cal, source = None, 'an invalid calibration: linear map'
        if cal:
            try:
                pen = load_pen(path)
                status += '; the pen (m80p)' if pen else '; no pen (no m80p section)'
            except ValueError as error:
                status += f'; no pen: {error}'
    invert, why = invert_override(args.invert_y)
    if why:
        status += f'; Y {"reversed" if invert == 1 else "as the processor gives it" if invert == 0 else "orientation"} by {why}'
    text = header(cal, sha, args.name, source, invert, pen)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    if not args.out.is_file() or args.out.read_text() != text:
        args.out.write_text(text)
    print(status, file=sys.stderr)


if __name__ == '__main__':
    main()
