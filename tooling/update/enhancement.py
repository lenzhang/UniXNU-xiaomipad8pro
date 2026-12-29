# SPDX-License-Identifier: GPL-2.0-or-later
"""The macOS-only part of a selective userland install. No shell commands from a pack are executed."""
import fcntl
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile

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


def destinations(root, name, path):
    """(live path, link target or None). Follow stage-step36p16.py's app2 layout and preserve the local DSP runtime."""
    group, inside = path.split('/', 1)
    if name == 'directmetal':
        if group == 'metallib':
            yield f'/usr/local/share/directmetal/{path}', None
        elif (root / 'Library/GPUBundles' / group).is_dir():
            yield f'/Library/GPUBundles/{path}', None
        else:
            yield f'/private/var/ngpu/app-library/Frameworks/{path}', None
            if not inside.startswith('Contents/_CodeSignature/'):
                target = f'/System/Volumes/Preboot/Cryptexes/App/System/Library/Frameworks/{path}'
                yield f'/private/var/ngpu/addons/{path}', target if inside.startswith('Contents/MacOS/') else None
    elif group == 'piano-ane':
        folder = '/private/var/piano/npu-dsp' if inside == package.SKELETON else '/usr/local/libexec'
        yield f'{folder}/{inside}', None
    elif group == 'fastrpc':
        yield f'/usr/local/libexec/piano-fastrpc/{inside}', None
    else:
        yield f'/usr/local/libexec/directinfer/{path}', None


def directory(root, path):
    """Do not let an existing symlink redirect a Data-volume write."""
    here = root
    for part in path.relative_to(root).parts:
        here /= part
        if here.is_symlink():
            raise Bad(f'symbolic link in pack destination: {here}')
        here.mkdir(exist_ok=True)
    return here


def merge_rows(previous, name, rows):
    """Keep the OS and peer pack entries. Identify files which have left this pack since its last install."""
    keep, retired = [], []
    replacing = {r[8].casefold() for r in rows}
    if previous.exists():
        for line in previous.read_text().splitlines():
            if not line or line.startswith('#'):
                keep.append(line)
                continue
            parts = line.split('\t')
            if len(parts) < 9:
                raise Bad(f'cannot read the installed file list {previous.name}')
            if parts[8].casefold() in replacing:
                continue
            if parts[0] == name:
                retired.append(parts)
            else:
                keep.append(line)
    return ''.join(line + '\n' for line in keep + ['\t'.join(row) for row in rows]), retired


def activate(root, payload, manifest, raw):
    """Stage under the OS installer lock. Publish the boot installer's merged list last, leaving the base stage ID alone."""
    name = manifest['name']
    state = directory(root, root / 'private/var/db/piano-userland')
    with (state / 'install.lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        stage = directory(root, root / 'private/var/piano/userland')
        files = directory(root, stage / 'files')
        with tempfile.TemporaryDirectory(dir=stage, prefix='.pack-') as tmp:
            work = Path(tmp)
            prepared = work / name
            shutil.copytree(payload, prepared)
            (prepared / 'manifest.json').write_bytes(raw)
            rows, changes = [], []
            for row in manifest['files']:
                path = row['path']
                for dest, link in destinations(root, name, path):
                    source = prepared / path
                    digest = row['sha256']
                    if link:
                        source = prepared / 'links' / path
                        source.parent.mkdir(parents=True, exist_ok=True)
                        source.write_bytes(link.encode())
                        digest = hashlib.sha256(link.encode()).hexdigest()
                    elif package.file_sha(source) != digest:
                        raise Bad(f'{path}: staged SHA-256 mismatch')
                    mode = '0755' if link or source.stat().st_mode & 0o111 else '0644'
                    staged = f'files/{name}/{source.relative_to(prepared)}'
                    rows.append([name, 'link' if link else 'file', '1', mode, 'root', 'wheel', digest, staged, dest, '-'])
                    new = work / f'new-{len(changes)}'
                    if link:
                        new.symlink_to(link)
                    else:
                        shutil.copyfile(source, new)
                        new.chmod(int(mode, 8))
                        if package.file_sha(new) != digest:
                            raise Bad(f'{path}: installed copy SHA-256 mismatch')
                    changes.append((root / dest.lstrip('/'), new))

            # Leave SHA256SUMS untouched: its digest identifies the OS stage for boot confirmation and rollback.
            effective = stage / 'manifest.packs.tsv'
            previous = effective if effective.exists() else stage / 'manifest.tsv'
            text, retired = merge_rows(previous, name, rows)
            for old in retired:
                # Remove only an unchanged former pack file. Never use a free-form destination for a removal.
                relative = old[7].removeprefix(f'files/{name}/').removeprefix('links/')
                if '/' not in relative or '..' in Path(relative).parts or old[8] not in {d for d, _ in destinations(root, name, relative)}:
                    raise Bad(f'invalid previous {name} entry')
                dest = root / old[8].lstrip('/')
                directory(root, dest.parent)
                if dest.is_symlink():
                    digest = hashlib.sha256(os.readlink(dest).encode()).hexdigest()
                elif dest.is_file():
                    digest = package.file_sha(dest)
                else:
                    continue
                if digest == old[6]:
                    changes.append((dest, None))
            receipt = state / 'receipt.tsv'
            if receipt.exists():
                (work / 'receipt.tsv').write_text(merge_rows(receipt, name, rows)[0])
                changes.append((receipt, work / 'receipt.tsv'))
            merged = work / 'manifest.tsv'
            merged.write_text(text)
            changes.extend([(files / name, prepared), (effective, merged)])
            publish(root, work, changes)


def publish(root, work, changes):
    """Each destination gets a new inode. Restore earlier files on a failed rename."""
    saved = []
    try:
        for dest, new in changes:
            directory(root, dest.parent)
            backup = work / f'old-{len(saved)}'
            if dest.is_symlink() or dest.is_file():
                os.link(dest, backup, follow_symlinks=False)
            elif dest.exists():
                if new is None or not new.is_dir():
                    raise Bad(f'a directory occupies {dest}')
                dest.rename(backup)
            else:
                backup = None
            saved.append((dest, backup))
            if new is None:
                dest.unlink()
            else:
                os.replace(new, dest)
    except BaseException:
        for dest, backup in reversed(saved):
            if dest.is_dir() and not dest.is_symlink():
                shutil.rmtree(dest)
            if backup is not None:
                os.replace(backup, dest)
            else:
                dest.unlink(missing_ok=True)
        raise
