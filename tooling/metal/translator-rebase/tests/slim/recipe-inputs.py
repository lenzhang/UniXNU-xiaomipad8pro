#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""List the translator files the live recipes read, by running the recipes' own code.

usage: recipe-inputs.py [CHECKOUT]

One line per input: recipe, position, git blob, path, and the files the recipe's filters let a patch change. Nothing is
built or fetched. Compare two checkouts with diff. A recipe whose input is missing fails here as it does in a build.
"""
import ast
import hashlib
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

METAL = Path('tooling/metal')
# build-air.sh applies its patches to a translator tree. Here git and patch report which files each one would change.
AIR = r'''
git() {
  case " $* " in
    *' apply '*) printf '%s\t' "${!#}" >&3; shift 3; command git apply --numstat "$@" | cut -f3 | paste -sd ' ' - >&3 ;;
    *' archive '*) tar -cf - -C "$FIXTURE" . ;;
  esac
}
function /usr/bin/patch {
  local input=-
  while (($#)); do if [ "$1" = -i ]; then input=$2; fi; shift; done
  printf '%s\t' "$input" >&3
  command git apply --numstat "$input" | cut -f3 | paste -sd ' ' - >&3
}
'''


def bash(script, *args, **env):
    result = subprocess.run(['/bin/bash', '-c', 'set -euo pipefail\n' + script, *map(str, args)],
                            env={'PATH': '/usr/bin:/bin:/usr/sbin:/sbin', 'LC_ALL': 'C', **env}, capture_output=True, text=True)
    if result.returncode:
        raise ValueError(f'{args[0]}: {result.stderr.strip() or "failed"}')
    return result.stdout.splitlines()


def section(path, first, last):
    """The lines of a shell recipe from the one matching FIRST up to and including the one matching LAST."""
    found = re.search(rf'^{first}.*?^{last}[^\n]*\n', path.read_text(), re.S | re.M)
    if not found:
        raise ValueError(f'{path}: no {first} section')
    return found[0]


def value(path, name, **scope):
    """What a Python recipe assigns to NAME, evaluated in SCOPE."""
    for node in ast.walk(ast.parse(path.read_text())):
        if isinstance(node, ast.Assign) and getattr(node.targets[0], 'id', None) == name:
            return eval(compile(ast.Expression(node.value), path, 'eval'), scope)
    raise ValueError(f'{path}: no {name}')


def air(root):
    recipe = root / METAL / 'direct-a830/build-air.sh'
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        version = tmp / 'fixture/crates/metal2vulkan/src/cache/mod.rs'
        version.parent.mkdir(parents=True)
        version.touch()
        staging = section(recipe, r'here=', r'mkdir -p "\$out/air"').rsplit('mkdir', 1)[0]
        rows = bash(f'exec 3>&1 1>&2\n{AIR}\n{staging}\nprintf "%s\\n" "${{patches[1]}}" >&3',
                    recipe, tmp / 'out', 'arm64e', tmp / 'out/unused.a',
                    DIRECT_A830_TRANSLATOR_GIT='fixture', FIXTURE=str(tmp / 'fixture'))
    # The second patch reaches patch(1) through sed, on standard input. The last row names it.
    return [(rows[-1] if name == '-' else name, files) for name, files in (row.split('\t') for row in rows[:-1])]


def direct(root):
    recipe = root / METAL / 'direct-a830/build.sh'
    patches = bash(section(recipe, 'shopt -s nullglob', 'shopt -u nullglob') + 'printf "%s\\n" "${patches[@]}"',
                   recipe, here=str(recipe.parent))
    sources = bash(section(recipe, r'sources=\(', r'\)') + 'printf "%s\\n" "${sources[@]}"', recipe)
    return [(name, '') for name in patches + [root / name for name in sources]]


def bridge(root):
    recipe = root / METAL / 'build-metal-bridge.py'
    return [(value(recipe, name, METAL_DIR=recipe.parent), '')
            for name in ('PIANO_PURGEABLE', 'PIANO_FUNCTION_CONSTANTS', 'PIANO_GENERIC_POINTERS')]


def release(root):
    paths = value(root / 'tooling/release/stage-step36p16.py', 'air_patches', metal=root / METAL)
    return [(path, '') for path in paths]


RECIPES = {'air': air, 'direct': direct, 'bridge': bridge, 'release': release}


def inputs(root):
    root = Path(root).resolve()
    rows = []
    for recipe, read in RECIPES.items():
        for order, (path, files) in enumerate(read(root)):
            path = Path(os.path.normpath(path))
            data = path.read_bytes()
            blob = hashlib.sha1(b'blob %d\0' % len(data) + data).hexdigest()
            rows.append((recipe, order, blob, path.relative_to(root).as_posix(), files))
    return rows


if __name__ == '__main__':
    try:
        for row in inputs(sys.argv[1] if len(sys.argv) > 1 else Path(__file__).resolve().parents[5]):
            print(*row, sep='\t')
    except (OSError, ValueError) as error:
        sys.exit(f'recipe-inputs: {error}')
