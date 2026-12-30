#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Touch input of the installation environment. This panel's controller hands the kernel raw frames, and the Linux port's piano-thp-live
turns them into an input device; it needs the electrode positions of the panel fitted, which this tablet's own Android has in odm."""
from pathlib import Path
import json
import os
import subprocess
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
from local import LocalSerial  # noqa: E402
from layout import note  # noqa: E402
import stock_firmware  # noqa: E402

LIVE = '/bin/piano-thp-live'
EXTRACT = Path(__file__).with_name('extract-thp-config.py')
CALIBRATION = '/run/piano/thp-calibration.json'
# Electrodes at even distances over the panel's 2136 x 3200 pixels, with the edge numbers of docs/drivers/touch.md: some pixels off where a
# finger is, enough for this installer's buttons and keys.
EVEN = dict(schema=1, rows=40, columns=60, units_per_pixel=10, invert_y=True, calibration=dict(
    row_map=[(2 * i + 1) * 2136 // 80 for i in range(40)], column_map=[(2 * i + 1) * 3200 // 120 for i in range(60)],
    row_maximum=21360, column_maximum=32000, edge_base=2700, edge_size=600, edge_gain=4350))
PROBE_SECONDS = 60   # the storage's, in init: both probe while it runs


def controller(shell):
    """The controller's node in /sys/class/misc, once its driver has bound."""
    for _ in range(PROBE_SECONDS):
        if found := sorted(shell.path('/sys/class/misc').glob('nvt-thp-*')):
            return found[0]
        time.sleep(1)
    raise ValueError('No touch controller')


def configuration(reader, panel):
    """Android's configuration of PANEL ('csot' or 'boe', as the kernel tells them apart)."""
    name = f'piano_nova_{panel}_thp_config.ini'
    found = next(reader.root('odm_a').rglob(name), None)
    if not found:
        raise ValueError(f'Android\'s odm has no {name}')
    return found


def calibrate(shell, node):
    """The fitted panel's electrode positions in CALIBRATION, from Android's configuration; EVEN ones where a later Android has it
    elsewhere or in another form: without touch nobody can type the Wi-Fi password."""
    output = shell.path(CALIBRATION)
    output.unlink(missing_ok=True)
    panel = '-'
    try:
        panel = (node / 'device/panel_vendor').read_text().strip()
        with stock_firmware.stock(shell) as reader:
            subprocess.run([sys.executable, EXTRACT, '--input', configuration(reader, panel), '--output', output], check=True)
        document = json.loads(output.read_text())
    except (ValueError, RuntimeError, OSError, subprocess.SubprocessError) as error:
        note('touch-configuration', panel=panel, taken='even-grid', error=str(error)[:200])
        document = EVEN
    document.setdefault('invert_y', True)
    output.parent.mkdir(parents=True, exist_ok=True)
    staged = output.with_name(output.name + '.tmp')
    staged.unlink(missing_ok=True)
    fd = os.open(staged, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, 'w') as stream:
        json.dump(document, stream, indent=2)
        stream.write('\n')
    os.replace(staged, output)


def main():
    shell = LocalSerial()
    node = controller(shell)
    calibrate(shell, node)
    while True:   # as piano-thp.service: the frames can stop for some seconds with the display
        subprocess.run([LIVE, CALIBRATION, f'/dev/{node.name}'])
        time.sleep(1)


if __name__ == '__main__':
    main()
