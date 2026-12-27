# SPDX-License-Identifier: BSD-2-Clause-Patent
"""This repository's programs (tooling/userland) in a new Data volume and beside an installed one. The release has them as the package its
own updater installs: userland-update.tar, whose files manifest.tsv names, and apply-update.sh, which holds the package's digest.

The donor's programs are in a volume of their own beside the kernel (image/build_volumes.py project). Ours are files of the Data volume
that install.sh keeps in place at every start, so a new Data volume gets them in the overlay, and an installed one from macOS's own
updater after the restart."""
import hashlib
import io
from pathlib import Path
import plistlib
import tarfile

STAGE = 'private/var/piano/userland'   # tooling/userland/stage.py --staging
BOOTSTRAP = 'Library/LaunchDaemons/com.unixnu.piano-userland-bootstrap.plist'   # stage.py SEED_BOOTSTRAP
PACKAGE, APPLY, SUMS = 'userland-update.tar', 'apply-update.sh', 'SHA256SUMS'


def digest(data):
    return hashlib.sha256(data).hexdigest()


def read(package):
    """{path in the stage: (bytes, mode)} of the package PACKAGE, each file as its SHA256SUMS lists it."""
    with tarfile.open(package) as tar:
        members = [m for m in tar if m.isfile()]
        top = {m.name.removeprefix('./').split('/', 1)[0] for m in members}
        prefix = f'{top.pop()}/' if len(top) == 1 else ''
        files = {m.name.removeprefix('./').removeprefix(prefix): (tar.extractfile(m).read(), m.mode & 0o777) for m in members}
    if SUMS not in files:
        raise ValueError(f'{Path(package).name} has no {SUMS}')
    listed = dict(reversed(line.split('  ', 1)) for line in files[SUMS][0].decode().splitlines())
    if listed != {name: digest(data) for name, (data, _) in files.items() if name != SUMS}:
        raise ValueError(f'{Path(package).name} differs from its {SUMS}')
    return files


def rows(files):
    """The manifest's rows: unit, kind, on, mode, owner, group, sha256, staged path, destination, label."""
    lines = files['manifest.tsv'][0].decode().splitlines()
    return [line.split('\t') for line in lines if line and not line.startswith('#')]


def stage(files):
    """The stage's name: the hash of its own list, as tooling/update/piano-update.sh stage() has it."""
    return digest(files[SUMS][0])


def unpack(files, directory):
    """The files in DIRECTORY, for the scan of their code directories."""
    for name, (data, mode) in files.items():
        path = Path(directory) / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        path.chmod(mode)


def add(overlay, files):
    """Append the programs to the overlay tar of a new Data volume: the stage, what it puts in place already in place, so that launchd
    and the window server find it at the first start, and the job that runs install.sh --boot at every start."""
    owners = {'root': 0, 'wheel': 0, 'admin': 80, 'staff': 20}
    job = plistlib.dumps({'Label': Path(BOOTSTRAP).stem, 'RunAtLoad': True,
                          'ProgramArguments': ['/bin/sh', '-c', f'sh /{STAGE}/install.sh --boot']})
    with tarfile.open(overlay, 'a') as tar:
        def put(name, data, mode, uid=0, gid=0):
            entry = tarfile.TarInfo(name)
            entry.mode, entry.uid, entry.gid, entry.size = mode, uid, gid, len(data)
            tar.addfile(entry, io.BytesIO(data))
        for name, (data, mode) in sorted(files.items()):
            put(f'{STAGE}/{name}', data, mode)
        for unit, kind, on, mode, owner, group, sha256, staged, destination, _ in rows(files):
            # A link is left to install.sh: its row names a place, not a file of the stage.
            if on == '1' and kind != 'link' and {owner, group} <= owners.keys():
                put(destination.lstrip('/'), files[staged][0], int(mode, 8), owners[owner], owners[group])
        put(BOOTSTRAP, job, 0o644)
