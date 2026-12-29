# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Extract the pinned guest and headers from the Linux build input directory."""
import errno
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import tempfile

from . import apfs_vm


def prepare_guest(work, inputs, guest, *, need_headers=True):
    base = work / 'tools'
    base.mkdir(exist_ok=True)
    root = base / ('guest-' + guest['release'])
    full_debs = guest['debs']
    kernel_debs = [d for d in full_debs if d['filename'].startswith('linux-image-')]
    debs = full_debs if need_headers else kernel_debs
    expected_full = hashlib.sha256(json.dumps([guest['release'], *(d['sha256'] for d in full_debs)]).encode()).hexdigest()
    expected = hashlib.sha256(json.dumps([guest['release'], *(d['sha256'] for d in debs)]).encode()).hexdigest()
    stamp = root / '.debs.sha256'
    valid = {expected_full} if need_headers else {expected_full, expected}
    if root.is_dir() and stamp.is_file() and stamp.read_text() in valid:
        return root
    with tempfile.TemporaryDirectory(dir=base) as temp:
        extracted = Path(temp) / 'root'
        for pin in debs:
            deb = inputs / pin['filename']
            if apfs_vm.sha256_file(deb) != pin['sha256']:
                raise ValueError(f'{deb}: wrong guest package digest')
            subprocess.run(['dpkg-deb', '-x', deb, extracted], check=True)
        (extracted / '.debs.sha256').write_text(expected)
        if root.exists():
            shutil.rmtree(root, ignore_errors=True)
        try:
            extracted.rename(root)
        except OSError as error:
            if (error.errno not in (errno.EEXIST, errno.ENOTEMPTY)
                    or not (root / '.debs.sha256').is_file()
                    or (root / '.debs.sha256').read_text() not in valid):
                raise
    return root


def builder(output, inputs):
    tools = apfs_vm.Tools(output)
    if not tools.kernel_image.is_file() or (not tools.prebuilt and not tools.headers.is_dir()):
        guest = prepare_guest(output, inputs, tools.lock['guest'], need_headers=not tools.prebuilt)
        tools.kernel_image = guest / 'boot' / ('vmlinuz-' + tools.release)
        tools.headers = guest / 'usr/src' / ('linux-headers-' + tools.release)
    return tools
