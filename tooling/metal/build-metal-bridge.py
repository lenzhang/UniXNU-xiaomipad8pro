#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build a path-remapped Apple Silicon static bridge from a trusted input manifest."""
import argparse
from contextlib import ExitStack
import hashlib
import importlib
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'kernel'))
kernel = importlib.import_module('build-kernel')
inputs = kernel.inputs
LEGACY_TRANSLATOR = '720ef1ce9ae2a2068999a8675717418b9416283e'
RELEASE_TRANSLATOR = '624bab3918de5b978e1101517abca2b4fa426565'
TARGET = 'arm64e-apple-darwin'
METAL_DIR = Path(__file__).resolve().parent
PIANO_PURGEABLE = METAL_DIR / 'turnip-a830/frontend/runtime/0001-piano-native-bo-purgeability.patch'
PIANO_DIRECT = METAL_DIR / 'c179/direct'
PIANO_FUNCTION_CONSTANTS = (METAL_DIR / 'translator-rebase/fork'
                            / '0010-translator-Ignore-undeclared-function-constant-values.patch')
PIANO_GENERIC_POINTERS = (METAL_DIR / 'nam-ssbo-range/source/bridge-inputs/patches'
                          / 'air-generic-private-pointers-installed.patch')


def verified_inputs(manifest):
    data = inputs.read_json(manifest)
    if data['schema'] != 1 or data['translator_commit'] not in (LEGACY_TRANSLATOR, RELEASE_TRANSLATOR):
        raise ValueError('unsupported bridge input schema or translator commit')
    if not re.fullmatch(r'nightly-\d{4}-\d{2}-\d{2}', data['rust_toolchain']):
        raise ValueError('rust_toolchain must name a dated Rust nightly')
    paths = {}
    for name in ('translator', 'native_metal', 'target_spec', 'cargo_lock'):
        entry = data[name]
        path = (manifest.parent / entry['path']).resolve(strict=True)
        if name in ('translator', 'native_metal'):
            if kernel.tree_digest(path) != entry['sha256']:
                raise ValueError(f'{name} tree SHA-256 mismatch')
        else:
            inputs.check_file(path, entry['sha256'])
        paths[name] = path
    target = inputs.read_json(paths['target_spec'])
    if (target.get('llvm-target'), target.get('abi'), target.get('llvm-abiname')) != ('arm64e-apple-macosx', 'pauthtest', 'pauthtest'):
        raise ValueError('expected the arm64e macOS pauthtest target specification')
    patches = data['patches']
    if not patches:
        raise ValueError('expected the ordered bridge patch series')
    runtime = hashlib.sha256(f"{data['translator_commit']}\n".encode())
    for entry in patches:
        path = (manifest.parent / entry['path']).resolve(strict=True)
        patch = path.read_bytes()
        if hashlib.sha256(patch).hexdigest() != entry['sha256']:
            raise ValueError(f'{path.name}: bridge patch SHA-256 mismatch')
        runtime.update(patch)
    return paths, data['rust_toolchain'], runtime.hexdigest()[:32], data['translator_commit']


def tool(*args):
    return subprocess.check_output(args, text=True).strip()


def build(paths, toolchain, runtime_id, translator_commit, output, piano_purgeable=False, piano_direct=False,
          arch='arm64e', installed_lineage=False):
    adapter = paths['native_metal']
    source = paths['translator']
    sdk = tool('xcrun', '--sdk', 'macosx', '--show-sdk-path')
    clang, clangxx, ar = [tool('xcrun', '--sdk', 'macosx', '--find', name) for name in ('clang', 'clang++', 'ar')]
    llvm_as = os.environ.get('LLVM_AS') or tool('xcrun', '--find', 'llvm-as')
    sysroot = tool('rustc', '+' + toolchain, '--print', 'sysroot')
    cargo_home = Path(os.environ.get('CARGO_HOME', Path.home() / '.cargo')).resolve()
    if any(output.is_relative_to(path) for path in (source, adapter)):
        raise ValueError('the bridge output must be outside the verified source directories')
    output.parent.mkdir(parents=True, exist_ok=True)
    with ExitStack() as cleanup:
        work = Path(cleanup.enter_context(tempfile.TemporaryDirectory(prefix='.bridge-', dir=output.parent)))
        def stage_patches(directory, component, patches):
            nonlocal runtime_id
            staged = Path(cleanup.enter_context(tempfile.TemporaryDirectory(
                prefix=f'.bridge-{component}-', dir=output.parent)))
            shutil.copytree(directory, staged, dirs_exist_ok=True, ignore=shutil.ignore_patterns('.git'))
            for patch in patches:
                subprocess.run(['/usr/bin/patch', '-f', '-F', '0', '-V', 'never',
                                '-r', '/dev/null', '-p1', '-i', patch], cwd=staged, check=True)
                runtime_id = hashlib.sha256(runtime_id.encode() + patch.read_bytes()).hexdigest()[:32]
            return staged

        translator_patches = [PIANO_PURGEABLE] if piano_purgeable else []
        if piano_direct:
            deferred = 'runtime-deferred-installed.patch' if installed_lineage else 'runtime-deferred.patch'
            translator_patches.extend((PIANO_DIRECT / 'runtime.patch', PIANO_DIRECT / deferred,
                                       PIANO_FUNCTION_CONSTANTS))
            if not installed_lineage:
                translator_patches.append(PIANO_GENERIC_POINTERS)
            adapter = stage_patches(adapter, 'adapter', [PIANO_DIRECT / "bridge.patch"])
        if translator_patches:
            source = stage_patches(source, 'translator', translator_patches)
        fixtures = source / 'crates/metal2vulkan-validation/fixtures/public'
        air_inputs = {
            'NMB_FIXTURE_AIR': fixtures / 'examples/runtime_examples.ll',
            'NMB_FC_AIR': fixtures / 'kernel_function_constant_gate_fold.ll',
            'NMB_SCANOUT_AIR': adapter / 'shaders/scanout_convert.ll',
        }
        env = dict(os.environ)
        for name, path in air_inputs.items():
            air = work / (path.stem + '.air')
            if translator_commit == RELEASE_TRANSLATOR:
                # Preserve the release AIR module identifier regardless of checkout location.
                with path.open('rb') as fixture:
                    subprocess.run([llvm_as, '-o', air, '-'], stdin=fixture, check=True)
            else:
                subprocess.run([llvm_as, '-o', air, path], check=True)
            env[name] = str(air)
        target = TARGET if arch == 'arm64e' else 'aarch64-apple-darwin'
        target_spec = target
        cargo_options = []
        if arch == 'arm64e':
            target_spec = work / (TARGET + '.json')
            target_spec.write_bytes(paths['target_spec'].read_bytes())
            cargo_options = ['-Zbuild-std=std,panic_unwind', '-Zjson-target-spec']
        (work / 'Cargo.lock').write_bytes(paths['cargo_lock'].read_bytes())
        manifest = work / 'Cargo.toml'
        manifest.write_text(f"""[package]
name = "native-metal-bridge"
version = "0.1.0"
edition = "2024"
[workspace]
[lib]
crate-type = ["staticlib"]
path = {json.dumps(str(adapter / 'bridge/NativeMetalBridge.rs'))}
[dependencies]
metal2vulkan = {{ path = {json.dumps(str(source / 'crates/metal2vulkan'))}, features = ["ash"] }}
metal2vulkan-runtime = {{ path = {json.dumps(str(source / 'crates/metal2vulkan-runtime'))} }}
libc = "0.2"
[profile.release]
panic = "unwind"
lto = "fat"
codegen-units = 1
""")
        remaps = ((source, '/bridge-sources/translator'), (adapter, '/bridge-sources/adapter'),
                  (work, '/bridge-sources/build'), (cargo_home, '/bridge-sources/cargo'),
                  (sysroot, '/bridge-sources/rust'))
        rustflags = [f'--remap-path-prefix={path}={label}' for path, label in remaps]
        if arch == 'arm64e':
            rustflags.insert(0, '-Zpointer-authentication=-init-fini')
        key = target.replace('-', '_')
        cflags = ['-target', f'{arch}-apple-macos14.0', '-isysroot', sdk,
                  *(f'-ffile-prefix-map={path}={label}' for path, label in remaps)]
        env.update(NMB_RUNTIME_ID=runtime_id, CARGO_ENCODED_RUSTFLAGS='\x1f'.join(rustflags),
                   SDKROOT=sdk, MACOSX_DEPLOYMENT_TARGET='14.0', CRATE_CC_NO_DEFAULTS='1',
                   CC_SHELL_ESCAPED_FLAGS='1', **{f'CC_{key}': clang, f'CXX_{key}': clangxx, f'AR_{key}': ar,
                                                f'CFLAGS_{key}': shlex.join(cflags),
                                                f'CXXFLAGS_{key}': shlex.join(cflags)})
        subprocess.run(['cargo', '+' + toolchain, 'build', '--locked', '--release', *cargo_options,
                        '--manifest-path', manifest, '--target', target_spec,
                        '--target-dir', work / 'target'], env=env, check=True)
        archive = work / 'target' / target / 'release/libnative_metal_bridge.a'
        digest = inputs.sha256(archive)
        archive.replace(output)
    print(f'PIANO_METAL_BRIDGE_SHA256={digest}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('manifest', type=Path)
    parser.add_argument('output', type=Path, nargs='?')
    parser.add_argument('--check-inputs', action='store_true', help='verify the manifest files without compiling')
    parser.add_argument('--piano-purgeable', action='store_true',
                        help='apply the native A830 allocation-safety patch to a staged c179 translator')
    parser.add_argument('--piano-direct', action='store_true',
                        help='enable native GPU segments in the c179 bridge')
    parser.add_argument('--installed-lineage', action='store_true',
                        help='use the Direct overlay for the installed lineage, which already carries AS8')
    parser.add_argument('--arch', choices=('arm64', 'arm64e'), default='arm64e',
                        help='Mach-O target architecture (default: arm64e)')
    args = parser.parse_args()
    if args.check_inputs == bool(args.output):
        parser.error('specify either --check-inputs or an output archive path')
    if args.installed_lineage and (not args.piano_direct or args.piano_purgeable):
        parser.error('--installed-lineage requires --piano-direct and already includes purgeability')
    try:
        paths, toolchain, runtime_id, translator_commit = verified_inputs(args.manifest.resolve(strict=True))
        if (args.piano_purgeable or args.piano_direct) and (translator_commit != RELEASE_TRANSLATOR or args.check_inputs):
            parser.error('bridge overlays require release inputs and an output archive')
        if args.check_inputs:
            print(f'Metal bridge inputs verified. Runtime ID {runtime_id}')
        else:
            build(paths, toolchain, runtime_id, translator_commit, args.output.resolve(), args.piano_purgeable,
                  args.piano_direct, args.arch, args.installed_lineage)
    except (OSError, ValueError, TypeError, KeyError, subprocess.CalledProcessError) as error:
        parser.exit(1, f'Metal bridge: {error}\n')


if __name__ == '__main__':
    main()
