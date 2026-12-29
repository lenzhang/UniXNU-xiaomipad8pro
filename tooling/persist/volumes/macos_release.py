# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The macOS this version carries, and how a system is told from another one."""
import hashlib
import json


def system_code(records):
    """The identity of a macOS system: SHA-256 of the Mach-O records (path, architecture, code directory hash) of its System and
    Preboot volumes, from the inventory of a system disk. They are Apple's, so every build of one macOS has the same. The Data
    volume's are left out: a recipe adds programs there, and an update does not write that volume."""
    system = sorted((r for r in records if not r['path'].startswith('/image/Data/')),
                    key=lambda r: (r['path'], r['cpu'], r['subtype']))
    return hashlib.sha256(json.dumps(system, sort_keys=True, separators=(',', ':')).encode()).hexdigest()


def check_release(records, release):
    """The caller supplies the identity from its verified release, independent of a particular OS version."""
    code = system_code(records)
    if code != release['root_code_sha256']:
        raise ValueError(f"the disk has root_code_sha256 {code}, expected {release['root_code_sha256']}")


def version_record(release, records, disk_bytes):
    return dict(macos=release['macos'], disk_bytes=disk_bytes, root_code_sha256=system_code(records))
