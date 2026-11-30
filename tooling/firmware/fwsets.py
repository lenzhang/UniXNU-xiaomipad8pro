#!/usr/bin/env python3
"""Shared helper for the build-time firmware known-set gates (PIANO_FWSET, default os3).

    from fwsets import active_set, find, matches

The JSONs carry hashes and sizes only (firmware/known-sets/README.md); no firmware blob is read or written
here. A build gate keeps its own build-time pin as the primary check and calls matches() on a miss: in the
active set -> accept with a loud line naming the file and the set; in no set -> refuse.
"""
import json
import os
from pathlib import Path

SETS_DIR = Path(__file__).resolve().parents[2] / 'firmware' / 'known-sets'


class FwSetError(Exception):
    pass


def load(set_id):
    """The known set's JSON by short name ("os3") or full id ("os3.0.303")."""
    for p in sorted(SETS_DIR.glob('*.json')):
        data = json.loads(p.read_text())
        if data.get('short_name') == set_id or data.get('id') == set_id:
            return data
    raise FwSetError(f'no known set "{set_id}" in {SETS_DIR}')


def active_set(env=None):
    """PIANO_FWSET (default os3)."""
    return load((env if env is not None else os.environ.get('PIANO_FWSET', 'os3')).strip() or 'os3')


def find(s, name):
    for r in s.get('files', []):
        if r['name'] == name:
            return r
    return None


def matches(r, nbytes, sha256hex):
    """1 when the row's (bytes, sha256) is exactly the given identity (whole file, or the pinned prefix)."""
    if not r:
        return False
    if r['bytes'] != nbytes or r['sha256'].lower() != sha256hex.lower():
        return False
    return True


def matches_prefix(r, nbytes, sha256hex):
    """The pinned first prefix_bytes of a file (Wi-Fi amss20's BHI image)."""
    if not r or not r.get('prefix_bytes'):
        return False
    return r['prefix_bytes'] == nbytes and r['prefix_sha256'].lower() == sha256hex.lower()
