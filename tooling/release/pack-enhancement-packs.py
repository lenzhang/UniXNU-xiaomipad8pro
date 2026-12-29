#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build either or both standalone arm64e userland packs. See docs/directmetal-directinfer.md."""
import argparse
import gzip
import hashlib
import json
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys
import tarfile
import tempfile

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
maint = runpy.run_path(str(HERE / 'pack-maint-release.py'))
sys.path.insert(0, str(REPO / 'tooling/update'))
import package  # noqa: E402

SHADERS = REPO / 'prebuilt/mac/metallib'


def tree(folder):
    if folder.is_symlink() or not folder.is_dir():
        raise ValueError(f'expected a directory: {folder}')
    for path in sorted(folder.rglob('*')):
        if path.is_symlink():
            raise ValueError(f'symlink in pack input: {path}')
        if not path.is_dir() and path.name != '.DS_Store':
            yield f'{folder.name}/{path.relative_to(folder).as_posix()}', path


def metal_files(bundle, shaders):
    yield from tree(bundle)
    # Keep these separate from the signed bundle. A build can replace individual checked-in shaders.
    checked = json.loads((SHADERS.parent / 'manifest.json').read_text())['members']
    files = {Path(p).name: SHADERS.parent / p for p in checked if p.startswith('metallib/') and p.endswith('.metallib')}
    if shaders:
        if not shaders.is_dir():
            raise ValueError(f'no shader directory {shaders}')
        files.update({p.name: p for p in shaders.glob('*.metallib')})
    for name, path in sorted(files.items()):
        if path.parent == SHADERS and package.file_sha(path) != checked[f'metallib/{name}']['sha256']:
            raise ValueError(f'{name}: prebuilt shader SHA-256 mismatch')
        yield f'metallib/{name}', path


def infer_files(root):
    # Select products, never the DSP firmware directory, intermediate objects or a framework source checkout.
    for name in (*package.ANE_PROGRAMS, package.SKELETON):
        yield f'piano-ane/{name}', root / 'piano-ane' / name
    rpc = root / 'fastrpc'
    if (root / 'piano-ane').is_symlink() or rpc.is_symlink():
        raise ValueError('expected local piano-ane and fastrpc products')
    for name in package.RPC_FILES:
        yield f'fastrpc/{name}', rpc / name
    for name in ('piano-fastrpc-dspqueue', 'libcalculator_skel.so', 'arm64e/piano-fastrpc-hello', 'arm64e/libcdsprpc.dylib',
                 'llama-hexagon/libggml-hexagon.dylib', 'llama-hexagon/libggml-base.0.dylib'):
        if (rpc / name).is_file():
            yield f'fastrpc/{name}', rpc / name
    # build-llama-hexagon.sh provides these loader names as links. Ship copies of the two known products.
    if (rpc / 'llama-hexagon/libggml-hexagon.dylib').is_file():
        yield 'fastrpc/llama-hexagon/libggml-htp.dylib', rpc / 'llama-hexagon/libggml-hexagon.dylib'
        yield 'fastrpc/llama-hexagon/libcdsprpc.so', rpc / 'libcdsprpc.dylib'
    for name in package.INFER_TOOLS:
        path = root / name
        if path.is_dir():
            yield from tree(path)
        elif path.is_file():
            yield f'{name}/{name}', path


def build(dist, name, version, abi, files, compression):
    archive_format = 'tar.gz' if compression == 'gzip' else 'tar.zst'
    archive = package.pack_filename(name, version, archive_format)
    manifest = f'{name}.manifest.json'
    gate = maint['guard'].Guard()
    items, rows = [], []
    with tempfile.TemporaryDirectory(dir=dist) as tmp:
        work = Path(tmp)
        for relative, source in sorted(files):
            if source.is_symlink() or not source.is_file():
                raise ValueError(f'{relative}: expected a regular build product')
            if source.name.startswith('fastrpc_shell_') or source.name in ('libc++.so.1', 'libc++abi.so.1'):
                raise ValueError(f'{relative}: vendor DSP runtime must stay on the tablet')
            if source.suffix.lower() in ('.gguf', '.safetensors'):
                raise ValueError(f'{relative}: keep model weights outside the tools directory')
            original = source.read_bytes()
            data = maint['neutral'](original)
            if issues := gate.member(relative, data):
                raise ValueError('compliance gate failed: ' + ', '.join(issues))
            if data != original and (any(maint['guard'].slices(original)) or '/Contents/' in relative):
                raise ValueError(f'{relative}: remove home paths before signing the Mach-O')
            if name == 'directmetal' and '/MacOS/' in relative:
                markers = re.findall(rb'piano-a830-uc-abi=(\d+)', data)
                if any(int(marker) != abi for marker in markers):
                    raise ValueError(f'{relative}: A830 ABI mismatch')
            clean = work / str(len(items))
            clean.write_bytes(data)
            executable = source.stat().st_mode & 0o111 or '/MacOS/' in relative or source.name in package.ANE_PROGRAMS
            items.append((relative, clean, 0o755 if executable else 0o644))
            rows.append(dict(path=relative, size=len(data), sha256=hashlib.sha256(data).hexdigest()))
        if compression == 'gzip':
            plain = work / 'pack.tar'
            maint['prebuilt']._write_deterministic_tar(plain, items)
            with plain.open('rb') as src, (work / archive).open('wb') as dst:
                with gzip.GzipFile(filename='', mode='wb', fileobj=dst, mtime=0) as stream:
                    shutil.copyfileobj(src, stream)
        else:
            maint['prebuilt']._pack_tar_zst(items, work / archive)
        meta = dict(name=name, version=version, arch='arm64e', abi_requirements={package.PACK_ABI[name]: abi},
                    files=rows, pack_sha256=package.file_sha(work / archive))
        # Original manifests implicitly name a .tar.zst archive.
        if compression == 'gzip':
            meta['archive_format'] = archive_format
        package.check_pack(meta, name)
        body = (json.dumps(meta, indent=2, sort_keys=True) + '\n').encode()
        if issues := gate.member(manifest, body):
            raise ValueError('compliance gate failed: ' + ', '.join(issues))
        (work / manifest).write_bytes(body)
        for product in (archive, manifest):
            (work / product).replace(dist / product)
            print(product)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--dist', type=Path, required=True)
    parser.add_argument('--version', default=(REPO / 'VERSION').read_text().strip())
    parser.add_argument('--metal', type=Path, help='signed NativeAdrenoMetal*.bundle')
    parser.add_argument('--shaders', type=Path, help='built .metallib overrides')
    parser.add_argument('--infer', type=Path, help='directory with piano-ane/, fastrpc/ and optional inference tools')
    parser.add_argument('--compression', choices=('gzip', 'zstd'), default='gzip', help='stock macOS tar reads gzip')
    args = parser.parse_args()
    if not (args.metal or args.infer):
        parser.error('supply --metal, --infer or both')
    if args.compression == 'zstd' and not shutil.which('zstd'):
        parser.error('zstd is required to build .tar.zst packs')
    args.dist.mkdir(parents=True, exist_ok=True)
    if args.metal:
        plugin = runpy.run_path(str(REPO / 'tooling/k27/plugin-name.py'))
        abi, selector, _, _ = plugin['definition'](REPO / 'package/PianoA830/adreno830/NativeAdrenoABI.h')
        if args.metal.name != selector + '.bundle':
            parser.error(f'A830 ABI {abi} needs {selector}.bundle')
        build(args.dist, 'directmetal', args.version, abi, metal_files(args.metal, args.shaders), args.compression)
    if args.infer:
        header = (REPO / 'package/PianoAne/PianoAneControl.h').read_text()
        abi = re.search(r'^#define\s+kPianoAneControlVersion\s+(\d+)', header, re.M)
        if not abi:
            parser.error('cannot determine PianoAne control ABI')
        build(args.dist, 'directinfer', args.version, int(abi[1]), infer_files(args.infer), args.compression)


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, package.Bad, tarfile.TarError, subprocess.CalledProcessError) as error:
        sys.exit(f'pack-enhancement-packs.py: {error}')
