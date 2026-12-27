#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Automatic ccache wiring for the C/C++/Objective-C++ builders (macOS and Linux).

ccache is used whenever it is on PATH and PIANO_NO_CCACHE is not set; PIANO_NO_CCACHE=1 (or any value) leaves the plain
compiler in place. The cache defaults to ~/Library/Caches/piano-ccache on macOS and ${XDG_CACHE_HOME:-~/.cache}/ccache
on Linux, bounded to 20G; CCACHE_DIR and CCACHE_MAXSIZE set by the caller win.

    ccache.py path      print the ccache binary when active, nothing when inactive
"""
import os
import shutil
import sys
from pathlib import Path


def active(env=None):
    """The ccache binary when ccache is on PATH and PIANO_NO_CCACHE is unset, else None."""
    env = os.environ if env is None else env
    if 'PIANO_NO_CCACHE' in env:
        return None
    return shutil.which('ccache', path=env.get('PATH'))


def prepare(env=None):
    """Running builders' entry point: set the bounded cache defaults and return the wrapper path (or None)."""
    env = os.environ if env is None else env
    found = active(env)
    if found:
        if sys.platform == 'darwin':
            default = Path.home() / 'Library/Caches/piano-ccache'
        else:
            default = Path(env.get('XDG_CACHE_HOME') or Path.home() / '.cache') / 'ccache'
        env.setdefault('CCACHE_DIR', str(default))
        env.setdefault('CCACHE_MAXSIZE', '20G')
    return found


def wrap(command, env=None):
    """COMMAND prefixed with ccache when active; a command already wrapped by ccache is left alone."""
    found = active(env)
    command = [str(part) for part in command]
    if found and not (command and Path(command[0]).name == 'ccache'):
        return [found, *command]
    return command


def main():
    if sys.argv[1:] != ['path']:
        raise SystemExit('usage: ccache.py path')
    found = active()
    if found:
        print(found)
    return 0


if __name__ == '__main__':
    sys.exit(main())
