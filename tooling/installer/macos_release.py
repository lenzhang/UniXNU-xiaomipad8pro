# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddmr6
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, image/macos_release.py.
# Changed: the pins are tooling/repro/pins.json, which names no digest of the system's code. The installer compares the installed system
# with the one its own installation recorded.
"""The macOS this version carries (tooling/repro/pins.json), and how a system is told from another one."""
import hashlib
import json

from board import REPO

PINS = REPO / 'tooling/repro/pins.json'


def system_code(records):
    """The identity of a macOS system: SHA-256 of the Mach-O records (path, architecture, code directory hash) of its System and
    Preboot volumes, from the inventory of a system disk. They are Apple's, so every build of one macOS has the same. The Data
    volume's are left out: an installation adds programs there, and an update does not write that volume."""
    system = sorted((r for r in records if not r['path'].startswith('/image/Data/')),
                    key=lambda r: (r['path'], r['cpu'], r['subtype']))
    return hashlib.sha256(json.dumps(system, sort_keys=True, separators=(',', ':')).encode()).hexdigest()


def build():
    return json.loads(PINS.read_text())['ipsw']['build']


def release():
    """The pinned macOS: its version with the build, as people read it."""
    pin = json.loads(PINS.read_text())['ipsw']
    return f'{pin["product_version"]} ({pin["build"]})'


def version_record(version, records, disk_bytes, args):
    """VERSION of the boot files that go with a system disk of DISK_BYTES whose inventory is RECORDS. ARGS: the kernel arguments this
    version ships, so that an update can tell what the user changed of them (menu_config.carry_args)."""
    return dict(version=version, macos=release(), disk_bytes=disk_bytes, root_code_sha256=system_code(records), args=args)
