# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The fitted panel's numbers for macOS's touch driver, fingers and pen, from the vendor's file in this tablet's own Android. A release has
none: without them the driver places fingers by even distances, and the Focus Pen never writes."""
import importlib.util
from pathlib import Path
import subprocess
import sys
import tempfile

from board import REPO
from layout import note
import stock_firmware
import touch

# Where tooling/update/piano-update.sh reads them at each start of macOS: the fingers' with the Focus Pen's, and the same with the Focus Pen
# Pro's. Two files, so that a macOS version kept from before, whose driver knows one pen, still reads the first.
PATH = 'EFI/UniXNU/piano-touch.numbers'
PRO_PATH = 'EFI/UniXNU/piano-touch-pro.numbers'
VENDORS = {'boe': 26, 'csot': 4}

_spec = importlib.util.spec_from_file_location('gen_touch_calibration', REPO / 'tooling/k27/gen-touch-calibration.py')
generator = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(generator)


def build(shell, target):
    """The files for the ESP, {its path there: the file in the folder TARGET}: the checked numbers as package/PianoTouch/PanelNumbers.h reads
    them. Empty, with a note, where Android has no such file or one of another form: nothing of an installation depends on it, and what an
    earlier one put on the ESP stays."""
    panel, files = '-', {}
    try:
        node = next(iter(sorted(shell.path('/sys/class/misc').glob('nvt-thp-*'))), None)
        if node is None:
            raise ValueError('No touch controller')
        panel = (node / 'device/panel_vendor').read_text().strip()
        with tempfile.TemporaryDirectory() as folder, stock_firmware.stock(shell) as reader:
            document = Path(folder) / 'calibration.json'
            done = subprocess.run([sys.executable, touch.EXTRACT, '--input', touch.configuration(reader, panel), '--output', document],
                                  capture_output=True, text=True)
            said = done.stderr.strip().splitlines() or ['']
            if done.returncode:
                raise ValueError(said[-1])
            fingers, pen, why = generator.load(document), None, ''
            pro = None
            try:
                pen = generator.load_pen(document)
                if not pen:
                    why = next((line.partition('UserWarning: ')[2] for line in said if 'UserWarning: ' in line), 'no profile of this pen')
            except ValueError as error:
                why = str(error)
            try:
                pro = generator.load_pen(document, 'pen')
            except ValueError as error:
                why = why or str(error)
        if fingers['project_vendor_id'] != VENDORS.get(panel):
            raise ValueError('The file is of another panel')
        target.mkdir(parents=True, exist_ok=True)
        for path, data in ((PATH, generator.pack(fingers, pen)), (PRO_PATH, pro and generator.pack(fingers, pro, pro=True))):
            if data:
                (target / Path(path).name).write_bytes(data)
                files[path] = target / Path(path).name
    except Exception as error:   # whatever a later Android's file does to the readers: an installation never stops here
        note('touch-numbers', panel=panel, taken='none', error=f'{type(error).__name__}: {error}'[:200])
        return {}
    note('touch-numbers', panel=panel, taken='+'.join(['fingers', *['pen'] * bool(pen), *['pro'] * bool(pro)]),
         **(dict(error=why[:200]) if why else {}))
    return files
