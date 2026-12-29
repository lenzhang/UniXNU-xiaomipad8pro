#!/usr/bin/env python3
"""Compile a driver as a relocatable arm64e kext object against the xnu-12377 build (same flags as the kernel's IOPlatformExpert.cpo).

    build-native-kext.py NAME SOURCE.cpp [SOURCE.cpp ...] [-I DIR ...] [--recipe-dir DIR]

Objects go to out/native-kexts/NAME/ (--out). The k27 KC builder (tooling/kc/build-kc-k27.sh) --native links them into the kernel collection (the driver refers to
classes of kexts of the collection, so it cannot be linked into the kernel).
"""
import argparse
import fnmatch
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

# UniXNU-piano provenance in tooling/k27/UPSTREAM.
from k27_tree import CONFIG, RECIPES, checked_sdk, find_sdk, k27_tree

PIANO = Path(__file__).resolve().parents[2]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('name')
parser.add_argument('sources', nargs='+')
parser.add_argument('-I', dest='includes', action='append', default=[])
parser.add_argument('-D', dest='defines', action='append', default=[], help='NAME[=VALUE], or U:NAME to undefine')
parser.add_argument('--extra-flag', dest='extra_flags', action='append', default=[],
                    help='a compiler flag appended to every source (use --extra-flag=VALUE for values starting with -; '
                         'e.g. --extra-flag=-Wframe-larger-than=384 for a kext whose frames must stay off the 16 KiB stack)')
parser.add_argument('--extra-flag-for', nargs=2, action='append', default=[], metavar=('SOURCE_GLOB', 'FLAG'),
                    help='append FLAG only to sources whose basename matches SOURCE_GLOB (fnmatch): the frame guard '
                         'stays on the kext\'s own TUs and off the shared sources of other packages it links '
                         '(e.g. --extra-flag-for "PianoFastrpc*" -Wframe-larger-than=384 with FatVolume.c from PianoPower)')
parser.add_argument('--out', type=Path, help='output directory (default: out/native-kexts/NAME of this repository)')
parser.add_argument('--obj', default='k27-native-obj', help='kernel object tree under out/x12377/build/xnu')
parser.add_argument('--recipe-dir', type=Path,
                    help='directory containing the relocated kernel compile recipes')
parser.add_argument('--c-recipe', default=RECIPES['.c'],
                    help="the kernel C file whose flags the C sources take (osfmk/DEVELOPMENT/startup.o.json for osfmk's private headers)")
args = parser.parse_args()
# The KC lane's kext loop (tooling/k27/build-native-image.sh) recompiles every kext source on every run; ccache turns the
# unchanged ones into hits. The shared rule (tooling/pipeline/ccache.py): ccache is used whenever it is on PATH and
# PIANO_NO_CCACHE is unset; a missing ccache leaves the plain compiler in place and says so. The cache is bounded
# (CCACHE_DIR, CCACHE_MAXSIZE: the shared defaults unless the caller set them). No sloppiness is set: the recipes'
# -fapple-kext, -Xclang and --driver-mode=g++ flags are hashed as ordinary arguments (the 2026-12-16 identity gate,
# docs/ci.md). CCACHE_BASEDIR is forced empty when the caller has not set it: a base_dir rewrites absolute paths under it
# into relative ones on the command line ccache hands the compiler, which changes __FILE__ and the debug info, i.e. the
# object (ccache's own "brittle hack" warning, man ccache base_dir).
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'pipeline'))
import ccache as ccache_rule
ccache = ccache_rule.prepare()
if ccache:
    os.environ.setdefault('CCACHE_BASEDIR', '')
elif 'PIANO_NO_CCACHE' in os.environ:
    print('ccache: disabled (PIANO_NO_CCACHE is set)', file=sys.stderr)
else:
    print('ccache: not on PATH; the kext objects compile without a cache', file=sys.stderr)
# The firmware known-set tables (piano-fwset) a kext embeds must be exactly what firmware/known-sets generates, never a
# host-test fixture set: selected by name on a real unit, a fixture's charger (MCA) property ids go on the wire, writes included.
# tooling/firmware/check-kext-fwsets.py compares every PianoFwSets.c it is given with a fresh generation and fails here, before
# the recipes are read or anything is compiled, so no wrapper can leave the check out.
for source in args.sources:
    if Path(source).name == 'PianoFwSets.c':
        checked = subprocess.run([sys.executable, str(PIANO / 'tooling/firmware/check-kext-fwsets.py'), str(Path(source).parent)])
        if checked.returncode:
            sys.exit(checked.returncode)
# Explicit raw recipes are also used to build the kernel's platform archives.
# The shell wrappers select the SDK before handing off their recipe directory.
raw = os.environ.get('K27_RECIPE_DIR')
sdk = None if args.recipe_dir or (raw and not os.environ.get('PIANO_K27_SDK')) else find_sdk()
if sdk:
    checked_sdk(sdk)
    tree = sdk / 'recipes'
    # /usr/bin/clang is an xcrun shim that injects the host macOS sysroot.
    compiler = (subprocess.check_output(['xcrun', '--find', 'clang'], text=True).strip()
                if sys.platform == 'darwin' else 'clang')
elif args.recipe_dir or raw:
    tree = args.recipe_dir or Path(raw)
else:
    tree = k27_tree() / 'out/x12377/build/xnu' / args.obj / CONFIG

recipes = {}
for suffix, name in {**RECIPES, '.c': args.c_recipe}.items():
    path = tree / name
    try:
        record = json.JSONDecoder().raw_decode(path.read_text())[0]
    except (OSError, ValueError) as error:
        sys.exit(f'Cannot read kext recipe {path}: {error}')
    if sdk:
        record['directory'] = record['directory'].replace('@SDK@', str(sdk))
        record['arguments'] = [arg.replace('@SDK@', str(sdk)) for arg in record['arguments']]
        if record['arguments'] and Path(record['arguments'][0]).name == 'ccache':
            del record['arguments'][0]     # this builder wraps the compiler itself
        record['arguments'][0] = compiler
    recipes[suffix] = record
out = args.out.resolve() if args.out else PIANO / 'out/native-kexts' / args.name
out.mkdir(parents=True, exist_ok=True)
if ccache:
    # The verdict printed below counts this kext only: the lane's kext loop is sequential, so zeroing the counters
    # at the start of every run keeps each kext's report its own (concurrent runs would mix their counters).
    subprocess.run([ccache, '--zero-stats'], capture_output=True, check=False)
objects, noisy = [], []
for source in args.sources:
    source = Path(source).resolve()
    destination = out / (source.stem + '.o')
    record = recipes['.c' if source.suffix == '.c' else '.cpp']
    command, arguments, index = [], record['arguments'], 0
    if arguments and Path(arguments[0]).name == 'ccache':
        # The kernel's make ran with CCACHE: drop its wrapper; this builder adds ccache once, by the shared rule.
        arguments, index = arguments[1:], 0
    while index < len(arguments):
        value = arguments[index]
        if value == record['file']:
            command.append(str(source))
        elif value == '-o':
            command += ['-o', str(destination)]
            index += 1
        elif value in ('-MF', '-MJ', '-MT', '-MQ'):
            index += 1
        elif value == '-Xclang' and arguments[index + 1].startswith('-W'):
            index += 1
        elif value not in ('-MD', '-MMD', '-MP', '-g') and not value.startswith('-W'):
            command.append(value)
        index += 1
    for include in args.includes:
        command += ['-I', str(Path(include).resolve())]
    # The headers several drivers share (PianoPowerContract.h: the power contract, docs/power.md §4), after the driver's own.
    command += ['-I', str(PIANO / 'package/include')]
    # The kext's name, for the shared protocols that tag their holder with it (PianoSpmi.h: the SPMI lock's owner word).
    command += [f'-DPIANO_KEXT_NAME="{args.name}"']
    for define in args.defines:
        command += ['-U', define[2:]] if define.startswith('U:') else ['-D', define]
    command += ['-Wall', '-Wextra', '-Werror', '-Wformat', '-Werror=format',
                '-Wno-unused-parameter', '-Wno-c99-designator', '-Wno-reorder-init-list',
                '-Wno-deprecated-enum-enum-conversion', '-Wno-unnecessary-virtual-specifier', '-Wno-missing-designated-field-initializers',
                '-Wframe-larger-than=2048']
    command += args.extra_flags
    for glob, flag in args.extra_flag_for:
        if fnmatch.fnmatch(source.name, glob):
            command.append(flag)
    env = dict(os.environ, CCC_OVERRIDE_OPTIONS='+-Wno-error=missing-designated-field-initializers')
    # The kernel's recipe names its compiler and target (arm64e-apple-ios) but no sysroot: an SDKROOT from the caller's
    # environment (a macOS SDK) would become the sysroot and fail -Wincompatible-sysroot (host checklist run of 2026-11-13).
    env.pop('SDKROOT', None)
    # Keep the language suffix so the SDK audit can resolve relative headers in the correct recipe cwd.
    if dep_root := os.environ.get('K27_KEXT_DEPS'):
        deps = Path(dep_root).resolve() / args.name
        deps.mkdir(parents=True, exist_ok=True)
        command += ['-MD', '-MF', str(deps / (source.name + '.d'))]
    if ccache:
        command = [ccache, *command]
    result = subprocess.run(command, cwd=record['directory'], capture_output=True, text=True, env=env)
    if result.returncode:
        sys.exit(result.stdout + result.stderr)
    if ccache and result.stderr.strip():
        # A success with compiler (or ccache) output is worth showing: -Werror turns warnings into errors, so anything
        # here is a diagnostic from a flag ccache could not simply hash, e.g. an option it does not know.
        noisy.append(f'{source.name}: {result.stderr.strip()}')
    objects.append(str(destination))
(out / 'objects.json').write_text(json.dumps(objects, indent=1) + '\n')
if ccache:
    # ccache's own verdict for this kext (the counters were zeroed before the loop): hits, misses and anything
    # uncacheable. A wrapper that silently caches nothing shows here as misses only.
    lines = subprocess.run([ccache, '--show-stats'], capture_output=True, text=True).stdout.splitlines()
    start = next((i for i, ln in enumerate(lines) if ln.startswith('Cacheable calls')), len(lines))
    stop = next((i for i, ln in enumerate(lines[start:], start) if ln.startswith('Local storage')), len(lines))
    print(f'ccache: {args.name} dir {os.environ["CCACHE_DIR"]}')
    for ln in lines[start:stop] or lines:
        print(f'ccache: {ln.strip()}')
    for line in noisy:
        print(f'ccache: compiler stderr: {line}', file=sys.stderr)
print(f'{args.name}: {len(objects)} object(s) in {out}')
