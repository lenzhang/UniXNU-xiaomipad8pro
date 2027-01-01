#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host test of tooling/k27/gen-touch-calibration.py: the synthetic calibration (tests/synthetic-calibration.json, made up) loads
and its header carries it; every kind of invalid file is refused with a reason and gives the linear-map header; with
PIANO_TOUCH_CALIBRATION (environment or ~/.config/piano/env) the unit's file loads too. Only properties are checked and printed:
never a value of the unit's maps.
    python3 calibration_gen_test.py
"""
import copy
import importlib.util
import json
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('gen', HERE.parents[2] / 'tooling/k27/gen-touch-calibration.py')
gen = importlib.util.module_from_spec(spec)
spec.loader.exec_module(gen)
failures = 0


def check(condition, what):
    global failures
    if not condition:
        print('FAIL', what)
        failures += 1


synthetic = json.loads((HERE / 'synthetic-calibration.json').read_text())
with tempfile.TemporaryDirectory() as tmp:
    def write(doc):
        path = Path(tmp) / 'c.json'
        path.write_text(json.dumps(doc))
        return path

    cal = gen.load(HERE / 'synthetic-calibration.json')
    check(cal['row_map'] == synthetic['calibration']['row_map'] and cal['project_vendor_id'] == 26 and cal['invert_y'] == -1,
          'synthetic loads')
    text = gen.header(cal, '7186ba60', 'kSynthetic', 'test')
    check('kSyntheticCalibrationPresent = true' in text and ', 21360, 32000, 2700, 600, 4350, 26, -1};' in text, 'synthetic header')
    check('kUnitCalibrationPresent = false' in gen.header(None, 'none', 'kUnit', 'test'), 'fallback header')
    # This unit's Y orientation from the build (PIANO_TOUCH_INVERT_Y): its own constant, with or without a calibration.
    check('kSyntheticInvertYOverride = -1;' in text, 'no override by default')
    check('kUnitInvertYOverride = 1;' in gen.header(None, 'none', 'kUnit', 'test', 1), 'override without a calibration')
    check('kSyntheticInvertYOverride = 0;' in gen.header(cal, '7186ba60', 'kSynthetic', 'test', 0), 'override 0')
    check(gen.invert_override('none') == (-1, '') and gen.invert_override('1')[0] == 1 and gen.invert_override('0')[0] == 0,
          'explicit overrides')
    import os
    saved = os.environ.get('PIANO_TOUCH_INVERT_Y')
    for value, want in (('1', 1), ('true', 1), ('0', 0), ('no', 0), ('', -1), ('maybe', -1)):
        os.environ['PIANO_TOUCH_INVERT_Y'] = value
        check(gen.invert_override('env')[0] == want, f'PIANO_TOUCH_INVERT_Y={value!r}')
    if saved is None:
        del os.environ['PIANO_TOUCH_INVERT_Y']
    else:
        os.environ['PIANO_TOUCH_INVERT_Y'] = saved

    def bad(mutate, why):
        doc = copy.deepcopy(synthetic)
        mutate(doc)
        try:
            gen.load(write(doc))
            check(False, f'invalid accepted: {why}')
        except ValueError:
            pass

    bad(lambda d: d.update(schema=2), 'schema 2')
    bad(lambda d: d.update(rows=41), '41 rows')
    bad(lambda d: d.update(units_per_pixel=1), 'units 1')
    bad(lambda d: d['calibration']['row_map'].pop(), 'row map too short')
    bad(lambda d: d['calibration']['row_map'].__setitem__(5, d['calibration']['row_map'][4]), 'row map not increasing')
    bad(lambda d: d['calibration']['column_map'].__setitem__(59, 3200), 'column beyond its maximum')
    bad(lambda d: d['calibration'].update(edge_size=10680), 'edge too wide')
    bad(lambda d: d['calibration'].update(edge_base=0), 'edge base 0')
    bad(lambda d: d['calibration'].pop('edge_gain'), 'edge gain missing')
    bad(lambda d: d['calibration'].update(row_maximum=40000), 'maximum beyond int16')
    bad(lambda d: d['calibration']['row_map'].__setitem__(0, -1), 'negative position')
    bad(lambda d: d['calibration']['row_map'].__setitem__(0, 1.5), 'non-integer position')
    bad(lambda d: d.update(invert_y=1), 'invert_y not a boolean')
    # The pen's section: carried field by field in PenCalibration's order; without a usable one the fingers' calibration stays.
    check(gen.load_pen(HERE / 'synthetic-calibration.json') is None, 'no pen section')
    check('kSyntheticPenCalibrationPresent = false;' in text and 'kSyntheticPenCalibration = {};' in text, 'header without a pen')
    pen = {key: list(range(7, 7 + 53 * count, 53)) if key.startswith('mapping') else list(range(count)) if count > 1 else number
           for number, (key, count) in enumerate(gen.PEN_FIELDS, 3)}
    pen.update(calibration_enabled=True, edge_40_left=-5)
    got = gen.load_pen(write(dict(synthetic, m80p=pen)))
    line = gen.header(cal, '7186ba60', 'kSynthetic', 'test', -1, got).split('kSyntheticPenCalibration = {', 1)[1]
    check(line.startswith('3, {7, 60,') and '{0, 1, 2, 3, 4, 5}, {0, 1, 2, 3, 4, 5}, true, 9, 10, 11, 12, -5, 14,' in line and
          line.split('};')[0].endswith('25, 26, 27, 28, 29'), 'header with a pen')

    def bad_pen(change, why):
        doc = dict(synthetic, m80p=dict(pen, **change))
        try:
            gen.load_pen(write(doc))
            check(False, f'invalid pen accepted: {why}')
        except ValueError:
            check(gen.load(write(doc))['row_map'] == cal['row_map'], f'fingers beside a pen with {why}')

    bad_pen({'mapping_40': pen['mapping_40'][:-1]}, 'a short map')
    bad_pen({'mapping_60': pen['mapping_60'][:-1] + [3200]}, 'a node past the panel')
    bad_pen({'tilt_angles': [0, 1, 1, 3, 4, 5]}, 'angles that do not grow')
    bad_pen({'coordinate_differences': [1, 2, 3, 4, 5, 6]}, 'differences not from 0')
    bad_pen({'tip_slope_60': 16}, 'a slope of 16')
    bad_pen({'calibration_enabled': 1}, 'a number for a flag')
    bad_pen({'kalman_q_min': 0}, 'a zero divisor')
    bad_pen({'move_lock_dis': None}, 'a missing number')
    bad_pen({'coordinate_resolution': 1001}, 'a resolution past the driver\'s')
    # The form for the running driver (PanelNumbers.h; read by tests/pen_delivery_host.cpp): head, words in order, checksum; no orientation.
    for with_pen, size in ((got, 988), (None, 448)):
        data = gen.pack(cal, with_pen)
        words = struct.unpack(f'<{(size - 8) // 4}i', data[8:])
        check(len(data) == size and data[:8] == b'PianoTN1' and words[:4] == (1, size, 26, int(bool(with_pen))) and
              list(words[4:44]) == cal['row_map'] and list(words[44:104]) == cal['column_map'] and
              struct.unpack('<I', data[-4:])[0] == zlib.crc32(data[:-4]), f'the packed form of {size} bytes')
    its = gen.load_pen(write(dict(synthetic, m80p=pen, pen=dict(pen, calibration_rate=9))), 'pen')
    other, first = gen.pack(cal, its, pro=True), gen.pack(cal, got)
    check(its['calibration_rate'] == 9 and len(other) == len(first) and other[:20] == first[:20] and other[20:24] == b'\2\0\0\0' and
          gen.load_pen(write(dict(synthetic, m80p=pen)), 'pen') is None, 'the Focus Pen Pro\'s, a form of its own')
    check(gen.pack(dict(cal, invert_y=1), got) == gen.pack(cal, got), 'invert_y is not packed')
    try:
        gen.pack(dict(cal, project_vendor_id=-1), None)
        check(False, 'packed without a panel')
    except ValueError:
        pass
    packed = Path(tmp) / 'numbers.bin'
    for doc, size in ((dict(synthetic, m80p=pen), 988), (dict(synthetic, m80p=dict(pen, kalman_q_min=0)), 448)):   # a bad pen costs the pen only
        packed.unlink(missing_ok=True)
        done = subprocess.run([sys.executable, gen.__file__, '--numbers', packed, write(doc)], capture_output=True, text=True)
        check(done.returncode == 0 and packed.stat().st_size == size and packed.stat().st_mode & 0o777 == 0o600, f'--numbers {size}')
        check(not any(str(v) in done.stderr for v in (cal['row_map'][3], cal['column_map'][9])), 'no number in the status line')
    doc = copy.deepcopy(synthetic)
    doc['invert_y'] = True
    check(gen.load(write(doc))['invert_y'] == 1, 'invert_y override')
    (Path(tmp) / 'broken.json').write_text('{not json')
    try:
        gen.load(Path(tmp) / 'broken.json')
        check(False, 'broken JSON accepted')
    except ValueError:
        pass

real = gen.configured_path()
if real and real.is_file():
    try:
        unit = gen.load(real)
        steps = [b - a for m in (unit['row_map'], unit['column_map']) for a, b in zip(m, m[1:])]
        check(unit['project_vendor_id'] in (4, 26) and 40 <= min(steps) and max(steps) <= 70 and
              (unit['row_maximum'], unit['column_maximum']) == (21360, 32000), 'unit calibration properties')
        print(f'unit calibration: valid (panel {gen.PANELS.get(unit["project_vendor_id"], "unknown")})')
    except ValueError as error:
        check(False, f'unit calibration invalid: {error}')
else:
    print('unit calibration: not configured (PIANO_TOUCH_CALIBRATION): its test skipped')
if failures:
    print(f'calibration generator tests: {failures} FAILED')
    sys.exit(1)
print('PASS: calibration generator (synthetic, 13 invalid kinds, fallback header, the Y override, the pen and 9 invalid kinds of it, the packed form)')
