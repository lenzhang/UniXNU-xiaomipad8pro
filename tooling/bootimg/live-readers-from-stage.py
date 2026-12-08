#!/usr/bin/env python3
"""The RAM-image reader proof (PIANO_BOOTARGS_LIVE_DIR) generated from an installed release's userland package.

    live-readers-from-stage.py USERLAND_PACKAGE_DIR OUTDIR

A RAM image that resumes an installed store (pool-only layout, data-persist=2: no volatile Data seed) cannot get its staged
boot-argument readers from a seed record, so tooling/bootimg/build-ram-images.py asks tooling/adt/boot_args.py check_userland()
for PIANO_BOOTARGS_LIVE_DIR: a directory with live.json and userland-update.tar, as `stage.py --live` writes them.

USERLAND_PACKAGE_DIR is the package an install keeps (SHA256SUMS next to stage/{install.sh,manifest.tsv,SHA256SUMS,files/...}).
OUTDIR gets
  userland-update.tar   the stage as stage.py's deterministic_tar writes it (prefix userland), what apply-update.sh installs
  live.json             archive_sha256 = that tar's sha256, files = every staged file that carries the merged boot-args ABI
                        (boot_args.merged_reader_destinations, as the stager decides it) with its manifest dest, and
                        source = {package, stage manifest sha256, package SHA256SUMS sha256, stage SHA256SUMS sha256}

Refused (exit 1, the reason named): the package SHA256SUMS or the stage's SHA256SUMS does not verify, a manifest row is missing its
file, no staged file is a merged reader, OUTDIR already holds a live.json or userland-update.tar (nothing is overwritten).
The logic is imported from boot_args.py and stage.py, never copied.
"""
import hashlib
import importlib.util
import json
import re
import sys
from pathlib import Path

DEVICE = Path(__file__).resolve().parents[2]
SUMS_LINE = re.compile(r'([0-9a-f]{64})  (\S+)')


def load(name, relative):
    spec = importlib.util.spec_from_file_location(name, DEVICE / relative)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


def sha(data):
    return hashlib.sha256(data).hexdigest()


def verify_sums(root, what):
    """SHA256SUMS in ROOT against the files it lists (relative paths, no escapes). Returns the sha256 of SHA256SUMS itself."""
    sums = root / 'SHA256SUMS'
    if sums.is_symlink() or not sums.is_file():
        raise SystemExit(f'{what}: no SHA256SUMS in {root}')
    problems, listed = [], 0
    for line in sums.read_text().splitlines():
        match = SUMS_LINE.fullmatch(line)
        if not match or any(part in ('', '.', '..') for part in match[2].split('/')):
            problems.append(f'malformed line {line!r}')
            continue
        listed += 1
        path = root / match[2]
        if path.is_symlink() or not path.is_file():
            problems.append(f'{match[2]}: listed, missing')
        elif sha(path.read_bytes()) != match[1]:
            problems.append(f'{match[2]}: sha256 differs from SHA256SUMS')
    if not listed:
        problems.append('lists no file')
    if problems:
        raise SystemExit(f'{what}: SHA256SUMS does not verify:\n  ' + '\n  '.join(problems[:20]) +
                         (f'\n  ... and {len(problems) - 20} more' if len(problems) > 20 else ''))
    return sha(sums.read_bytes())


def check_rows_have_files(stage):
    """Every manifest.tsv row's staged file is on disk (named before the general SHA256SUMS check, which would say the same less plainly)."""
    for name in ('manifest.tsv', 'install.sh'):
        if not (stage / name).is_file():
            raise SystemExit(f'{stage}: no {name}')
    missing = []
    for number, line in enumerate((stage / 'manifest.tsv').read_text().splitlines(), 1):
        fields = line.split('\t')
        if line and not line.startswith('#') and len(fields) == 10 and not (stage / fields[7]).is_file():
            missing.append(f'manifest.tsv line {number}: {fields[8]} has no file {fields[7]}')
    if missing:
        raise SystemExit(f'{stage}: a manifest row is missing its file:\n  ' + '\n  '.join(missing[:20]))


def package_stage(package):
    """(rows, tree) of PACKAGE/stage: manifest rows (10 fields), tree {staged path: (bytes, mode)} as stage.py's staging_tree makes it."""
    stage_py = load('piano_userland_stage', 'tooling/userland/stage.py')
    stage = package / 'stage'
    try:
        rows, files = stage_py.read_staging(stage)
    except SystemExit as error:
        raise SystemExit(str(error).replace(f'--carry {stage}', f'{stage}: stage does not verify')) from error
    modes = {row[7]: 0o755 if int(row[3], 8) & 0o111 else 0o644 for row in rows}
    tree = {name: (data, modes.get(name, 0o755 if name == 'install.sh' else 0o644)) for name, data in files.items()}
    tree['SHA256SUMS'] = ((stage / 'SHA256SUMS').read_bytes(), 0o644)
    return stage_py, rows, tree


def generate(package, outdir):
    package, outdir = Path(package).resolve(), Path(outdir)
    if not package.is_dir():
        raise SystemExit(f'{package}: not a directory')
    sums_sha = verify_sums(package, 'package')
    check_rows_have_files(package / 'stage')
    stage_sums_sha = verify_sums(package / 'stage', 'stage')
    stage_py, rows, tree = package_stage(package)
    boot_args = load('piano_boot_args', 'tooling/adt/boot_args.py')
    files = {row[8]: tree[row[7]][0] for row in rows}
    readers = sorted(boot_args.merged_reader_destinations(files))
    if not readers:
        raise SystemExit(f'{package}: no staged file carries the merged boot-args ABI ({boot_args.READER_ABI!r}); '
                         'the stage is not a reader source')
    for name in ('live.json', 'userland-update.tar'):
        if (outdir / name).exists():
            raise SystemExit(f'{outdir / name}: exists; this tool never overwrites a proof')
    archive = stage_py.deterministic_tar(tree, 'userland')
    by_dest = {row[8]: row for row in rows}
    record = {
        'note': 'PIANO_BOOTARGS_LIVE_DIR proof generated by tooling/bootimg/live-readers-from-stage.py from an installed userland '
                'package; the readers are the staged files that carry "kern.piano_bootargs\\0PianoBootArgs ABI 1" '
                '(piano-usbnet-address via piano-bootargs.sh).',
        'archive_sha256': sha(archive),
        'files': [{'dest': dest, 'merged_bootargs': True, 'unit': by_dest[dest][0], 'sha256': by_dest[dest][6]} for dest in readers],
        'source': {'package': str(package), 'stage_manifest_sha256': sha(tree['manifest.tsv'][0]),
                   'package_sha256sums_sha256': sums_sha, 'stage_sha256sums_sha256': stage_sums_sha},
    }
    outdir.mkdir(parents=True, exist_ok=True)
    (outdir / 'userland-update.tar').write_bytes(archive)
    (outdir / 'live.json').write_text(json.dumps(record, indent=1) + '\n')
    return record


def main(argv):
    if len(argv) != 3 or argv[1] in ('-h', '--help'):
        print(__doc__, file=sys.stderr)
        return 0 if len(argv) == 2 and argv[1] in ('-h', '--help') else 2
    record = generate(argv[1], argv[2])
    print(f'{argv[2]}: userland-update.tar sha256 {record["archive_sha256"][:16]}, {len(record["files"])} reader(s):')
    for item in record['files']:
        print(f'  {item["dest"]}')
    return 0


if __name__ == '__main__':
    try:
        sys.exit(main(sys.argv))
    except SystemExit as error:
        if isinstance(error.code, str):
            print(f'live-readers-from-stage: {error.code}', file=sys.stderr)
            sys.exit(1)
        raise
