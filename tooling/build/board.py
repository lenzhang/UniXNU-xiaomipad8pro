# SPDX-License-Identifier: BSD-2-Clause-Patent
# Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tools/board.py.
"""The board a build is for: boards/piano, or the directory tooling/build/build --board-dir names. The build takes the
paths of the board's files, its parameters and its driver modules from here.

A board directory holds modules.toml, which says where the board's parameters (board.toml), device tree source, drivers and
kext descriptors are and which drivers it has."""
import os
from pathlib import Path
import tomllib

REPO = Path(__file__).resolve().parents[2]
DEFAULT = REPO / 'boards/piano'
DIR = Path(os.environ.get('BOARD_DIR', DEFAULT))   # tooling/build/build --board-dir sets it for the steps it runs
MANIFEST = DIR / 'modules.toml'
_manifest = tomllib.loads(MANIFEST.read_text())
TOML, DTS, DRIVERS, KEXTS = (Path(os.path.normpath(DIR / _manifest[name]))
                             for name in ('board', 'device_tree', 'drivers', 'kexts'))
CONFIG = tomllib.loads(TOML.read_text())
LIST = Path(os.path.normpath(DIR / _manifest['modules'])) if isinstance(_manifest['modules'], str) else None


def _names(text):
    rows = (line.split('#', 1)[0].split() for line in text.splitlines())
    return [row[0] for row in rows if row]


# What the kernel collection links, in this order.
MODULES = (*(_names(LIST.read_text()) if LIST else _manifest['modules']), *_manifest.get('stack', []))
STACK = tuple(_manifest.get('stack', []))
GROUPS = _manifest['group']   # {group: its modules, what compiles them and what they include}
OUTSIDE = not DIR.is_relative_to(REPO)


def descriptor(name):
    """The descriptor of a module: the board's own, or one of the shared drivers'."""
    own = KEXTS / f'{name}.json'
    return own if own.is_file() else REPO / 'tooling/k27/kext' / f'{name}.json'


def find(name):
    """A path of modules.toml: in the board's drivers, or in this repository's."""
    return next((root / name for root in (DRIVERS, DIR, REPO / 'package', REPO) if (root / name).exists()), REPO / name)


def sources(group):
    return [find(name) for name in GROUPS[group].get('sources', GROUPS[group]['modules'])]
