#!/usr/bin/env python3
"""Host tests of tooling/bootimg/live-readers-from-stage.py (python3 -I tooling/bootimg/test-live-readers-from-stage.py [PACKAGE]).

A synthetic package (written with stage.py's own staging_tree) always runs. A real installed userland package runs too when given
as PACKAGE or in LIVE_READERS_REAL_PACKAGE, with LIVE_READERS_REAL_EXPECT = a hand proof's live.json whose reader dests must be
the generated set; both are skipped (and said so) when absent.
"""
import hashlib
import importlib.util
import json
import os
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
DEVICE = HERE.parents[1]


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


tool = load('live_readers_tool', HERE / 'live-readers-from-stage.py')
stage = tool.load('piano_userland_stage', 'tooling/userland/stage.py')
ba = tool.load('piano_boot_args', 'tooling/adt/boot_args.py')
LIBEXEC = '/usr/local/libexec/'
sha = tool.sha


def refused(wanted, call, *args, **kwargs):
    try:
        call(*args, **kwargs)
    except SystemExit as error:
        assert wanted in str(error), f'wanted {wanted!r}, got {error}'
        return
    raise AssertionError(f'expected refusal: {wanted}')


def write_package(root, units):
    """A package like an install keeps: stage/ from stage.py's staging_tree, SHA256SUMS over stage/ files."""
    built = []
    for unit, dest, data in units:
        built.append(({'unit': unit, 'kind': 'file', 'on': True, 'mode': '0755', 'owner': 'root:wheel', 'sha256': sha(data),
                       'name': Path(dest).name, 'dest': dest, 'label': '-'}, data))
    tree = stage.staging_tree({}, built)
    for name, (data, mode) in tree.items():
        path = root / 'stage' / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        path.chmod(mode)
    seal(root)
    return tree


def seal(root):
    """Rewrite the package SHA256SUMS from the files under stage/."""
    lines = [f'{sha(p.read_bytes())}  {p.relative_to(root)}\n' for p in sorted((root / 'stage').rglob('*')) if p.is_file()]
    (root / 'SHA256SUMS').write_text(''.join(lines))


def units():
    abi = ba.READER_ABI
    return [('pianousb-shell', LIBEXEC + 'pianousb-shell', b'\xcf\xfa\xed\xfe' + abi),
            ('piano-rotated', LIBEXEC + 'piano-rotated', b'\xcf\xfa\xed\xfe' + abi + b'more'),
            ('piano-brightness-sync', LIBEXEC + 'piano-brightness-sync', b'\xcf\xfa\xed\xfe' + abi),
            ('piano-usbnet-address', LIBEXEC + 'piano-usbnet-address', b'. "$(dirname "$0")/piano-bootargs.sh"'),
            ('piano-usbnet-address', LIBEXEC + 'piano-bootargs.sh', b'sysctl -n kern.piano_bootargs'),
            ('piano-other', '/usr/local/bin/piano-other', b'no reader here')]


def accepted_by_boot_args(outdir, mutate=None):
    """The check build-ram-images runs (boot_args.check_userland with live=True and the layer) on a line whose readers all need it."""
    line = 'piano-boot-args=ram'
    pad = 'piano-pad=' + 'a' * (1016 - len(line) - len(' piano-pad= '))
    adt = ba.with_set(ba.tiny_adt(), 'ram', [pad, 'piano-usb-shell=1', 'piano-usb-net=1', 'piano-rotate=2'])
    with tempfile.TemporaryDirectory() as tmp:
        kc = Path(tmp) / 'kernel'
        kc.write_bytes(ba.KC_MARKER + ba.MERGED_SYSCTL_MARKER)
        ba.check_userland({'fixture': line}, adt, kc, live=True, layer=outdir)


def test_synthetic():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        package = root / 'pkg'
        tree = write_package(package, units())
        out = root / 'out'
        record = tool.generate(package, out)
        dests = [f['dest'] for f in record['files']]
        assert dests == sorted([LIBEXEC + n for n in ('pianousb-shell', 'piano-rotated', 'piano-brightness-sync', 'piano-usbnet-address')]), dests
        assert all(f['merged_bootargs'] is True for f in record['files'])
        archive = (out / 'userland-update.tar').read_bytes()
        assert record['archive_sha256'] == sha(archive) == sha(stage.deterministic_tar(tree, 'userland'))
        written = json.loads((out / 'live.json').read_text())
        assert written['source']['stage_manifest_sha256'] == sha((package / 'stage/manifest.tsv').read_bytes())
        assert written['source']['package_sha256sums_sha256'] == sha((package / 'SHA256SUMS').read_bytes())
        assert written['source']['package'] == str(package.resolve())
        # (2) boot_args accepts it, refuses a tampered tar
        accepted_by_boot_args(out)
        (out / 'userland-update.tar').write_bytes(archive + b'tampered')
        refused('userland-update.tar differs from live.json', accepted_by_boot_args, out)
        # no overwrite of an existing proof
        refused('never overwrites', tool.generate, package, out)
        # without the usbnet helper the usbnet reader is not a reader (boot_args' own rule), the others are
        partial = root / 'pkg-partial'
        write_package(partial, [u for u in units() if not u[1].endswith('piano-bootargs.sh')])
        assert LIBEXEC + 'piano-usbnet-address' not in [f['dest'] for f in tool.generate(partial, root / 'out-partial')['files']]
        # (3) a package whose SHA256SUMS does not verify is refused: a changed file, a missing file, a stale line
        bad = root / 'pkg-bad'
        write_package(bad, units())
        (bad / 'stage/files/piano-other/piano-other').write_bytes(b'changed after the install')
        refused('SHA256SUMS does not verify', tool.generate, bad, root / 'out-bad')
        assert not (root / 'out-bad').exists()
        seal(bad)
        (bad / 'stage/install.sh').write_bytes(b'x')
        refused('SHA256SUMS does not verify', tool.generate, bad, root / 'out-bad')
        seal(bad)
        (bad / 'SHA256SUMS').write_text((bad / 'SHA256SUMS').read_text() + f'{"0" * 64}  stage/files/ghost\n')
        refused('listed, missing', tool.generate, bad, root / 'out-bad')
        nosums = root / 'pkg-nosums'
        write_package(nosums, units())
        (nosums / 'SHA256SUMS').unlink()
        refused('no SHA256SUMS', tool.generate, nosums, root / 'out-nosums')
        # the stage's own SHA256SUMS is checked too (package sums refreshed, stage sums stale)
        stale = root / 'pkg-stale'
        write_package(stale, units())
        (stale / 'stage/files/piano-other/piano-other').write_bytes(b'changed')
        seal(stale)
        refused('stage: SHA256SUMS does not verify', tool.generate, stale, root / 'out-stale')
        # a manifest row missing its file
        gone = root / 'pkg-gone'
        write_package(gone, units())
        (gone / 'stage/files/piano-other/piano-other').unlink()
        seal(gone)
        refused('a manifest row is missing its file', tool.generate, gone, root / 'out-gone')
        # no reader at all
        none = root / 'pkg-none'
        write_package(none, [units()[-1]])
        refused('no staged file carries the merged boot-args ABI', tool.generate, none, root / 'out-none')
        # the command line exit code and message
        import subprocess
        run = subprocess.run([sys.executable, '-I', '-B', str(HERE / 'live-readers-from-stage.py'), str(none), str(root / 'out-none')],
                             capture_output=True, text=True)
        assert run.returncode == 1 and 'no staged file carries' in run.stderr, (run.returncode, run.stderr)
        run = subprocess.run([sys.executable, '-I', '-B', str(HERE / 'live-readers-from-stage.py'), str(package), str(root / 'out-cli')],
                             capture_output=True, text=True)
        assert run.returncode == 0 and LIBEXEC + 'piano-rotated' in run.stdout, (run.returncode, run.stderr)
    print('synthetic package: PASS')


def test_real(package, expect):
    with tempfile.TemporaryDirectory() as tmp:
        out = Path(tmp) / 'out'
        record = tool.generate(package, out)
        got = {f['dest'] for f in record['files']}
        if expect:
            hand = {f['dest'] for f in json.loads(Path(expect).read_text())['files']}
            assert got == hand, f'generated {sorted(got)} != hand proof {sorted(hand)}'
        assert len(got) == 4, sorted(got)
        accepted_by_boot_args(out)
        archive = out / 'userland-update.tar'
        data = archive.read_bytes()
        archive.write_bytes(data[:-512] + bytes(512) if data[-512:] != bytes(512) else data + bytes(512))
        refused('differs from live.json', accepted_by_boot_args, out)
        print(f'real package {package.name}: PASS ({len(got)} readers{", equal to the hand proof" if expect else ""})')


def main():
    test_synthetic()
    package = (sys.argv[1:] or [os.environ.get('LIVE_READERS_REAL_PACKAGE', '')])[0]
    if package and Path(package).is_dir():
        test_real(Path(package), os.environ.get('LIVE_READERS_REAL_EXPECT'))
    else:
        print('real package: SKIP (no PACKAGE argument or LIVE_READERS_REAL_PACKAGE)')


if __name__ == '__main__':
    main()
