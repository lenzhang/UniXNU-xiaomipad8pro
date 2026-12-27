# SPDX-License-Identifier: GPL-2.0-or-later
"""compute.sh's elsewhere() for the suites written in Python."""
import os
import subprocess
import sys
from pathlib import Path

REMOTE = Path(__file__).with_name('remote')


def elsewhere(command, ins=(), outs=()):
    """None when the caller runs the step itself; with PIANO_COMPUTE=build the exit code of the command on the build machine."""
    where = os.environ.get('PIANO_COMPUTE', 'mac')
    if where == 'mac':
        return None
    if where != 'build':
        sys.exit(f'PIANO_COMPUTE is build or mac, not {where}')
    options = [word for flag, paths in (('--in', ins), ('--out', outs)) for path in paths for word in (flag, str(path))]
    env = {name: value for name, value in os.environ.items() if not name.startswith(('PIANO_K27_', 'K27_'))}   # as in compute.sh
    return subprocess.run([str(REMOTE), 'run', '--tree', str(REMOTE.parents[2]), *options, '--', *map(str, command)], env=env).returncode
