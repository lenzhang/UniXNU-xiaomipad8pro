#!/usr/bin/env python3
"""The Turnip ICD's input key: every repository file build-turnip-a830.sh compiles into libvulkan_freedreno.dylib, plus the
external inputs it verifies (the Mesa tree digest, the weak-bind helper, the ICD architecture).

Why: a release producer reuses a built ICD across steps, and its provenance used to name only the Mesa patches. The ICD also
compiles the headers the build stages into its ABI directory (tu-darwin-abi-dir), among them
tooling/metal/turnip-a830/frontend/NativeAdrenoDirectShared.h: Mesa patch 0032 reserves the Direct partition only when that
header's native_adreno_direct_requested() says so. A header change with a reused ICD left the bundle on Turnip, silently.
With this key a header change is a different key, and the release stager refuses a producer whose ICD record names other inputs.

The staged headers are read from build-turnip-a830.sh itself (its `put SOURCE "$O/abi/NAME"` lines), so a header added to the
ABI directory there is in the key without a change here.

    turnip_icd_key.py inputs [--repo R] [--abi PATH]                      the repository inputs, {path: sha256}
    turnip_icd_key.py write --mesa-digest D --bind-digest B --arch A --icd ICD [--repo R] [--abi PATH] RECORD.json
    turnip_icd_key.py check [--repo R] --icd ICD RECORD.json             exit 1 when the ICD or its inputs differ
"""
import argparse
import hashlib
import json
import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
SCRIPT = 'tooling/metal/build-turnip-a830.sh'
TURNIP = 'tooling/metal/turnip-a830'
DEFAULT_ABI = 'package/PianoA830/adreno830/NativeAdrenoABI.h'
RECORD_NAME = 'turnip-icd.inputs.json'
STAGED = re.compile(r'^put "(\$ABI|\$P/[^"$]+)" "\$O/abi/[^"]+"', re.M)


def digest(path):
    with open(path, 'rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def staged_headers(repo=REPO):
    """The repository paths build-turnip-a830.sh stages into the ICD's ABI directory ($ABI is the kernel ABI header)."""
    text = (Path(repo) / SCRIPT).read_text()
    found = [DEFAULT_ABI if source == '$ABI' else f'{TURNIP}/{source[3:]}' for source in STAGED.findall(text)]
    if DEFAULT_ABI not in found or len(found) != len(set(found)):
        raise SystemExit(f'{SCRIPT}: cannot read the staged ABI headers ({found})')
    return found


def inputs(repo=REPO, abi=None):
    """{repository path: sha256} of every repository file the ICD build compiles or follows."""
    repo = Path(repo)
    paths = [SCRIPT, *staged_headers(repo), *(p.relative_to(repo).as_posix() for p in sorted((repo / TURNIP / 'mesa').glob('*.patch')))]
    out = {}
    for name in paths:
        source = Path(abi) if (abi and name == DEFAULT_ABI) else repo / name
        out[name] = digest(source)
    return out


def key(tree, mesa_digest, bind_digest, arch):
    body = json.dumps({'inputs': tree, 'mesa_tree_sha256': mesa_digest, 'bind_helper_sha256': bind_digest, 'arch': arch},
                      sort_keys=True, separators=(',', ':'))
    return hashlib.sha256(body.encode()).hexdigest()


def record(repo, mesa_digest, bind_digest, arch, icd, abi=None):
    tree = inputs(repo, abi)
    return {'key': key(tree, mesa_digest, bind_digest, arch), 'inputs': tree, 'mesa_tree_sha256': mesa_digest,
            'bind_helper_sha256': bind_digest, 'arch': arch, 'icd_sha256': digest(icd)}


def check(repo, icd, saved):
    """None when ICD is the record's build and the record's repository inputs are this tree's, else the reason."""
    if digest(icd) != saved.get('icd_sha256'):
        return f'the ICD {digest(icd)[:16]} is not the recorded build {str(saved.get("icd_sha256"))[:16]}'
    tree = inputs(repo)
    changed = sorted(name for name in set(tree) | set(saved.get('inputs', {})) if tree.get(name) != saved['inputs'].get(name))
    if changed:
        return 'the ICD was built from other inputs than this tree: ' + ', '.join(changed)
    if key(saved['inputs'], saved['mesa_tree_sha256'], saved['bind_helper_sha256'], saved['arch']) != saved.get('key'):
        return 'the record\'s key does not match its own inputs'
    return None


def release_check(repo, record_path, icd):
    """For the release stager: the producer's ICD record, verified against this tree; its fields for the provenance."""
    record_path = Path(record_path)
    if not record_path.is_file():
        raise SystemExit(f'no ICD input record {record_path}: rebuild the Turnip ICD with tooling/metal/build-turnip-a830.sh '
                         f'--icd-only, which writes it beside libvulkan_freedreno.dylib, and stage it as {RECORD_NAME}')
    saved = json.loads(record_path.read_text())
    reason = check(repo, icd, saved)
    if reason:
        raise SystemExit(f'{record_path}: {reason}: rebuild the Turnip ICD (build-turnip-a830.sh --icd-only)')
    return {'icd_key': saved['key'], 'icd_inputs': saved['inputs'], 'mesa_tree_sha256': saved['mesa_tree_sha256'],
            'icd_record_sha256': digest(record_path)}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    parser.add_argument('command', choices=('inputs', 'write', 'check'))
    parser.add_argument('record', nargs='?', type=Path)
    parser.add_argument('--repo', type=Path, default=REPO)
    parser.add_argument('--abi', type=Path, help='the kernel ABI header the build staged (PIANO_A830_ABI)')
    parser.add_argument('--mesa-digest')
    parser.add_argument('--bind-digest')
    parser.add_argument('--arch')
    parser.add_argument('--icd', type=Path)
    args = parser.parse_args(argv)
    if args.command == 'inputs':
        print(json.dumps(inputs(args.repo, args.abi), indent=1, sort_keys=True))
        return 0
    if args.record is None or args.icd is None:
        parser.error(f'{args.command} needs RECORD.json and --icd')
    if args.command == 'write':
        if not (args.mesa_digest and args.bind_digest and args.arch):
            parser.error('write needs --mesa-digest, --bind-digest and --arch')
        saved = record(args.repo, args.mesa_digest, args.bind_digest, args.arch, args.icd, args.abi)
        args.record.write_text(json.dumps(saved, indent=1, sort_keys=True) + '\n')
        print(f'ICD input key {saved["key"][:16]} ({len(saved["inputs"])} repository inputs) -> {args.record}')
        return 0
    reason = check(args.repo, args.icd, json.loads(args.record.read_text()))
    print(reason or 'ICD input record matches this tree')
    return 1 if reason else 0


if __name__ == '__main__':
    sys.exit(main())
