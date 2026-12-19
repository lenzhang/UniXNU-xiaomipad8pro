#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Name the loader in a package step's kit compose script: the one delta the loader adds to the Step 77 package path.

  patch-run-compose.py KIT/logs/run-compose.sh --firmware-volume FD_BUILD_DIR \\
      --loader pad1=SIGNED.img [--selector-key pad1=PUBLIC.pem] [--boot-logo pad1=LOGO.bin] [--loader pad2=...]

The make/rekit scripts of the package step (wt-s36pNN-make.sh) copy the previous kit's run-compose.sh and, for pad1, rewrite its
`--selector-v2 pad1=<image>` with a regex. Run this after that rewrite: every `--selector-v2 PAD=` of the script takes the
unit's signed loader (and its --selector-key / --boot-logo when given), and one `--firmware-volume` names the loader's FD build
directory (tooling/firmware/build-fd.sh output, the volume inside every loader). Idempotent; the script is replaced atomically.
Every unit the compose script names must have a --loader; a --loader for a unit it does not name is refused.
"""
import argparse
import os
import re
import shlex
import sys
from pathlib import Path

PADS = ('pad1', 'pad2')


def pairs(items, option):
    result = {}
    for item in items:
        pad, sep, value = item.partition('=')
        if pad not in PADS or not sep or not value or pad in result:
            raise SystemExit(f'{option} {item!r}: PAD=VALUE with PAD in {PADS}, once per unit')
        result[pad] = Path(value).resolve()
    return result


def patch(text, loaders, keys, logos, volume):
    """TEXT, the compose script, with its units' --selector-v2 set to LOADERS (+ KEYS, LOGOS) and one --firmware-volume."""
    named = re.findall(r'--selector-v2 (pad\d)=\S+', text)
    if not named:
        raise SystemExit('the compose script has no --selector-v2 PAD=IMAGE: not a Step 3.6.27+ unit kit script')
    if set(named) != set(loaders):
        raise SystemExit(f'the compose script names units {sorted(set(named))}; --loader names {sorted(loaders)}: one loader per unit')
    for option, mapping in (('--selector-key', keys), ('--boot-logo', logos)):
        if set(mapping) - set(loaders):
            raise SystemExit(f'{option} names a unit without a --loader: {sorted(set(mapping) - set(loaders))}')
        text = re.sub(rf' {re.escape(option)} pad\d=\S+', '', text)
    text = re.sub(r' --firmware-volume \S+', '', text)

    def unit(match):
        pad = match.group(1)
        extra = ''.join(f' {option} {pad}={shlex.quote(str(mapping[pad]))}' for option, mapping in
                        (('--selector-key', keys), ('--boot-logo', logos)) if pad in mapping)
        return f'--selector-v2 {pad}={shlex.quote(str(loaders[pad]))}{extra}'

    text = re.sub(r'--selector-v2 (pad\d)=\S+', unit, text)
    last = list(re.finditer(r'--selector-v2 pad\d=\S+(?: --selector-key pad\d=\S+)?(?: --boot-logo pad\d=\S+)?', text))[-1]
    return text[:last.end()] + f' --firmware-volume {shlex.quote(str(volume))}' + text[last.end():]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('script', type=Path)
    parser.add_argument('--loader', action='append', default=[], metavar='PAD=SIGNED_IMAGE', required=True)
    parser.add_argument('--selector-key', action='append', default=[], metavar='PAD=PUBLIC.pem')
    parser.add_argument('--boot-logo', action='append', default=[], metavar='PAD=FILE')
    parser.add_argument('--firmware-volume', type=Path, required=True)
    args = parser.parse_args()
    loaders, keys, logos = pairs(args.loader, '--loader'), pairs(args.selector_key, '--selector-key'), pairs(args.boot_logo, '--boot-logo')
    for what, path in [*((f'--loader {p}', v) for p, v in loaders.items()), *((f'--selector-key {p}', v) for p, v in keys.items()),
                       *((f'--boot-logo {p}', v) for p, v in logos.items())]:
        if not path.is_file():
            raise SystemExit(f'{what}: {path} is not a file')
    if not (args.firmware_volume / 'piano-uefi-A-bundled.fd').is_file():
        raise SystemExit(f'--firmware-volume {args.firmware_volume}: no piano-uefi-A-bundled.fd (a build-fd.sh output directory)')
    text = patch(args.script.read_text(), loaders, keys, logos, args.firmware_volume.resolve())
    temp = args.script.with_name(args.script.name + '.new')
    temp.write_text(text)
    os.chmod(temp, args.script.stat().st_mode & 0o777)
    os.replace(temp, args.script)
    print(f'{args.script}: loader for {", ".join(sorted(loaders))}, firmware volume {args.firmware_volume.name}')


if __name__ == '__main__':
    sys.exit(main())
