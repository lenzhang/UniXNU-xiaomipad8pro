# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline Linux build stages. Inputs are verified plain members supplied by the Piano build."""
import argparse
import json
from pathlib import Path

from . import boot, build_volumes, guest
from .installation import Window


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    stages = parser.add_subparsers(required=True, dest='stage')
    build = stages.add_parser('bundle')
    build.add_argument('layout', type=Path)
    build.add_argument('members', type=Path)
    build.add_argument('output', type=Path)
    build.add_argument('--data-seed', type=Path)
    scan = stages.add_parser('inventory')
    scan.add_argument('bundle', type=Path)
    scan.add_argument('scanner', type=Path)
    scan.add_argument('output', type=Path)
    scan.add_argument('inputs', type=Path)
    bind = stages.add_parser('bind')
    bind.add_argument('disk', type=Path)
    bind.add_argument('adt', type=Path)
    esp = stages.add_parser('esp')
    for name in ('bundle', 'layout', 'kc', 'adt', 'trust', 'esp'):
        esp.add_argument(name, type=Path)
    args = parser.parse_args(argv)
    if args.stage == 'bind':
        args.adt.write_bytes(boot.bind(args.adt.read_bytes(), json.loads(args.disk.read_text())))
        return
    if args.stage == 'esp':
        return boot.package(args.bundle, json.loads(args.layout.read_text()), args.kc, args.adt, args.trust, args.esp)
    inputs = args.layout.parent if args.stage == 'bundle' else args.inputs
    tools = guest.builder(args.output.resolve(), inputs)
    if args.stage == 'bundle':
        window = Window.layout(json.loads(args.layout.read_text()))
        images = {name: args.members / filename for name, filename in (
            ('OS', 'OS.dmg'), ('Cryptex1,SystemOS', 'SystemOS.cryptex.dmg'), ('Cryptex1,AppOS', 'App.cryptex.dmg'))}
        return build_volumes.bundle(tools, window, images, {'data_seed': args.data_seed}, args.output)
    return build_volumes.inventory(tools, args.bundle/'disk.img', json.loads((args.bundle/'disk.json').read_text()),
                                   args.scanner, args.output/'inventory.bin')


if __name__ == '__main__':
    main()
