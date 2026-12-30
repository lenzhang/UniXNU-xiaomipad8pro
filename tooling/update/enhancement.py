# SPDX-License-Identifier: GPL-2.0-or-later
"""Verify a userland pack in macOS (updater.py --pack --dry-run). install-pack.sh is the one that installs."""
import os
import re
import shutil
import subprocess
import sys
import tarfile

import package
from package import Bad


def running_abi(name):
    """Read what the running drivers advertise, independently of the release or installed programs."""
    if name == 'directmetal':
        command = ['ioreg', '-r', '-k', 'MetalPluginName', '-d', '1', '-l', '-w', '0']
        pattern = r'"MetalPluginName"\s*=\s*"NativeAdrenoMetal(\d+)"'
    else:
        command = ['sysctl', '-n', 'machdep.piano_ane_state']
        pattern = r'^version=(\d+)$'
    output = subprocess.run(command, text=True, capture_output=True)
    versions = set(re.findall(pattern, output.stdout, re.M))
    if output.returncode or len(versions) != 1:
        raise Bad(f'cannot determine running kernel ABI for {name} from {command[0]}')
    return {package.PACK_ABI[name]: int(versions.pop())}


def unpack(archive, manifest, payload):
    """Copy only verified regular files into a private empty tree. Never interpret a tar link or extract metadata."""
    mode = 'r:gz' if manifest.get('archive_format') == 'tar.gz' else 'r:zst'
    if mode == 'r:zst' and sys.version_info < (3, 14):
        # sudo's PATH has no Homebrew folder.
        zstd = shutil.which('zstd', path=os.environ.get('PATH', os.defpath) + ':/usr/local/bin:/opt/homebrew/bin')
        if not zstd:
            raise Bad('zstd is required to unpack .tar.zst with this Python (Homebrew: brew install zstd)')
        plain = archive.with_suffix('')
        subprocess.run([zstd, '-qd', archive, '-o', plain], check=True)
        archive, mode = plain, 'r:'
    expected = {row['path']: row for row in manifest['files']}
    payload.mkdir()
    with tarfile.open(archive, mode) as tar:
        for member in tar:
            row = expected.pop(member.name, None)
            if not row or not member.isfile() or member.size != row['size']:
                raise Bad(f'unexpected, duplicate or damaged pack member: {member.name}')
            target = payload / member.name
            target.parent.mkdir(parents=True, exist_ok=True)
            with tar.extractfile(member) as reader, target.open('xb') as out:
                shutil.copyfileobj(reader, out)
            if target.stat().st_size != row['size'] or package.file_sha(target) != row['sha256']:
                raise Bad(f'{member.name}: file SHA-256 mismatch')
            target.chmod(0o755 if member.mode & 0o111 else 0o644)
    if expected:
        raise Bad(f'missing pack member: {next(iter(expected))}')
