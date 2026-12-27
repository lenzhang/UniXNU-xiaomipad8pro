# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tools/build (stage_file, checkout).
# Changed: a file of its own, and a pinned file comes through transfer.py: over several connections, resumed, and in the inputs
# directory only once it is whole and is the pinned one.
"""The pinned files and git trees the installation environment is built from. Each is fetched once into the inputs directory, where every
later build finds it."""
import shutil
import subprocess
import sys

import transfer


def stage_file(pin, inputs, destination):
    """PIN's file (url, filename, sha256) at DESTINATION, from INPUTS or, the first time, from its URL into INPUTS."""
    if destination.is_file() and transfer.digest(destination) == pin['sha256']:
        return
    source = inputs / pin['filename']
    if not source.is_file():
        inputs.mkdir(parents=True, exist_ok=True)
        try:
            transfer.get(pin['url'], source, transfer.Progress(None, 'download', 0), pin['sha256'])
        except (OSError, ValueError) as error:
            sys.exit(f'{error}\nSupply the pinned input at {source}')
    shutil.copyfile(source, destination)
    if transfer.digest(destination) != pin['sha256']:
        sys.exit(f'Wrong {pin["filename"]} digest. Supply the pinned input at {source}')


def checkout(name, pin, inputs, destination):
    """PIN's commit (url, commit) checked out at DESTINATION, from INPUTS/git/NAME when that has it."""
    def git(*args, **options):
        return subprocess.run(['git', '-C', partial, *args], check=True, **options)

    if (destination / '.git').exists():
        head = subprocess.check_output(['git', '-C', destination, 'rev-parse', 'HEAD'], text=True).strip()
        if head != pin['commit']:
            sys.exit(f'{destination}: expected {pin["commit"]}, found {head}')
        return
    # Fetch into a sibling and rename it into place, so a fetch that fails (the network) leaves no empty
    # repository at destination for the next run to trip over; the next run discards the sibling.
    source, partial = inputs / 'git' / name, destination.with_name(destination.name + '.partial')
    shutil.rmtree(partial, ignore_errors=True)
    partial.mkdir(parents=True)
    git('init', '-q')
    git('remote', 'add', 'origin', pin['url'])
    # A local cache made for an earlier pin may lack the commit: then fetch it from the pinned URL.
    try:
        git('fetch', '-q', '--depth=1', source if source.is_dir() else 'origin', pin['commit'], stderr=subprocess.DEVNULL)
    except subprocess.CalledProcessError:
        git('fetch', '-q', '--depth=1', 'origin', pin['commit'])
    git('checkout', '-q', '--detach', pin['commit'])
    partial.rename(destination)
