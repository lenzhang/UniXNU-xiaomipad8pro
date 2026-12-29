#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Configure the cloned tree, using its pins and its existing compiler and pipeline contracts."""
import getpass
import hashlib
import importlib
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile
import tomllib

from piano_inputs import AVB, LOCK, REPO, fetch

sys.path.insert(0, str(REPO / 'tooling/kernel'))
kernel = importlib.import_module('build-kernel')


def run(label, *args, **kwargs):
    result = subprocess.run(args, capture_output=True, **kwargs)
    if result.returncode:
        raise SystemExit(f'{label} failed (exit {result.returncode})')
    return result.stdout.decode().strip()


def developer_tools():
    def brew(name):
        return Path(run(name, 'brew', '--prefix', name))

    llvm = brew('llvm') / 'bin'
    return dict(DEVELOPER_DIR=os.getenv('DEVELOPER_DIR') or run('Xcode selection', 'xcode-select', '-p'),
                LLVM_BIN=llvm, LLVM_AS=llvm / 'llvm-as', LLVM_NM=llvm / 'llvm-nm',
                K27_GNU_SED_BIN=brew('gnu-sed') / 'libexec/gnubin', BISON_BIN=brew('bison') / 'bin',
                PATH=os.environ['PATH'], CARGO_BUILD_JOBS='4', JOBS='4')


# The checkouts the configured site and check-host.sh rely on: kernel mirror (xnu and the platform/Apple
# pins K27_PLATFORM_SOURCE_ROOT reads), the UEFI check-host pair (UniXNU and Mu-Silicium-piano), and the
# kits and modules the native kext builders and A830 host tests stage.
UPSTREAM_PINS = (
    'UniXNU', 'UniXNU-sm8750-common', 'Mu-Silicium', 'AdrenoFirmware', 'uefi-sheng', 'xnu', 'ArmCpu',
    'ArmDTPlatform', 'libdispatch', 'libplatform', 'AvailabilityVersions', 'DarwinBoot', 'AppleKeyStoreState',
    'GopFramebuffer', 'RamBlock', 'XnuPrelink', 'ArmSmmu4K', 'AdrenoPM4',
)


def upstreams(root):
    # Keep the Direct builders' revision and fetch source together. c179 uses the
    # same translator archive as build-air, outside that builder's temporary tree.
    metal = REPO / 'tooling/metal'
    toolchain = json.loads((metal / 'c179/bridge-inputs/c179.json').read_text())['rust_toolchain']
    run('Rust and rust-src', 'rustup', 'toolchain', 'install', toolchain, '--profile', 'minimal', '--component', 'rust-src')
    for kind, script in [('translator', 'build-air.sh'), ('mesa', 'build.sh')]:
        text = (metal / 'direct-a830' / script).read_text()
        revision = re.search(r'^revision=(\w+)$', text, re.M)[1]
        url = re.search(r'fetch --depth=1 (\S+) "\$revision"', text)[1]
        path = root / (kind + '.git')
        run(kind, 'git', 'init', '-q', '--bare', path)
        run(kind, 'git', '-C', path, 'fetch', '-q', '--depth=1', url, revision)
        run(kind, 'git', '-C', path, 'cat-file', '-e', revision + '^{commit}')
    run('unixnu.lock sources', sys.executable, 'scripts/fetch-pins.py', '--only', ','.join(UPSTREAM_PINS),
        env=dict(os.environ, UNIXNU_RESEARCH=str(root)), cwd=REPO)


def settings(root, inputs, pins, tools):
    sdk = inputs / 'k27-kext-sdk'
    upstream = root / 'sources'
    kdk = inputs / 'kernel/kdk'
    headers = sdk / 'headers'
    kernel_env = dict(K273_KC=inputs / 'k273/kc/kc273-mac17j.bin', K27_SOURCE_REPO=upstream / 'xnu',
                      K27_PLATFORM_SOURCE_ROOT=upstream, K27_BASELINE_DIR=inputs / 'kernel/baseline',
                      K27_REFERENCE_KERNEL=inputs / 'kernel/reference.macho',
                      K27_REFERENCE_KERNEL_SHA256=pins['kernel/reference.macho']['sha256'],
                      LD_CLASSIC=inputs / 'kernel/ld-classic', LD_CLASSIC_SHA256=pins['kernel/ld-classic']['sha256'],
                      K27_KDK_HEADERS=kdk, K27_KDK_HEADERS_SHA256=kernel.tree_digest(kdk.resolve()))
    env = dict(tools, UNIXNU_RESEARCH=upstream, PIANO_V110=inputs / 'v110', PIANO_GPU_FW=inputs / 'firmware',
               IR_LIB=inputs / 'ir/irlib.bin',
               K27_KC=inputs / 'k27/kc27.bin', K273_INPUTS=root / 'k273',
               K273_BASE_TRUST=inputs / 'kernel.macho.trustcache', PIANO_DTB=inputs / 'piano-boot.dtb',
               PIANO_BASE_TRUST=inputs / 'kernel.macho.trustcache',
               PIANO_K27_SDK=sdk, K27_KEXT_HEADERS=headers, K27_KEXT_HEADERS_SHA256=kernel.tree_digest(headers.resolve(), kernel.KEXT_HEADERS))
    return dict(repo=str(REPO), work=str(root / 'work'), trunk='main', jobs=4, env=env, kernel_env=kernel_env,
                collection_env=dict(KC_LINE='k273', KC_COMPACT_LINKEDIT='1', KC_BASE=kernel_env['K273_KC'],
                                    PIANO_KEXT_PROFILE='usbhost-a2', IOMFB_ABI_REFERENCE_KC=env['K27_KC']),
                inputs={'piano-boot.dtb': env['PIANO_DTB']},
                bundle_env=dict(DIRECT_A830_TRANSLATOR_GIT=upstream / 'translator.git',
                                DIRECT_A830_MESA_GIT=upstream / 'mesa.git'),
                kit={'avbtool': inputs / 'v110' / AVB})


def add_owner(site, owner, root):
    """Only an explicitly selected private folder. No discovery of identities, credentials or keys."""
    if not owner:
        return
    folder = Path(owner).expanduser()
    if not folder.is_dir() and ':' in owner:
        # A previous copy can be the only local rollback record. Leave it intact.
        folder = Path(tempfile.mkdtemp(prefix='owner-', dir=root)) / 'private'
        run('Owner copy from development Mac', 'scp', '-qr', '--', owner, folder)
    folder = folder.resolve(strict=True)
    site['env']['PIANO_OWNER_DIR'] = folder
    private = tomllib.loads((folder / 'site.toml').read_text().replace('{owner}', json.dumps(str(folder))[1:-1]))
    for key, value in private.items():
        if isinstance(value, dict):
            site.setdefault(key, {}).update(value)
        else:
            site[key] = value


def toml(data):
    lines = []
    def table(values, prefix):
        for key, value in values.items():
            if not isinstance(value, dict):
                lines.append(f'{json.dumps(key)} = {json.dumps(str(value) if isinstance(value, Path) else value)}')
        for key, value in values.items():
            if isinstance(value, dict):
                path = [*prefix, json.dumps(key)]
                lines.append('\n[' + '.'.join(path) + ']')
                table(value, path)
    table(data, [])
    return '\n'.join(lines) + '\n'


def configure(site, config):
    config.mkdir(parents=True, exist_ok=True)
    site_file = config / 'build-site.toml'
    env = {k: str(v) for section in ('env', 'kernel_env', 'bundle_env') for k, v in site[section].items()}
    env['PIANO_PIPELINE_CONFIG'] = str(site_file)
    content = toml(site)
    tomllib.loads(content)
    with tempfile.TemporaryDirectory(dir=config) as tmp:
        stage = Path(tmp)
        for name, text in [(site_file.name, content),
                           ('build.env', ''.join(f'export {k}={shlex.quote(v)}\n' for k, v in env.items()))]:
            file = stage / name
            file.write_text(text)
            file.chmod(0o600)
            file.replace(config / name)


def self_test(site):
    env = dict(os.environ, **{k: str(v) for k, v in site['env'].items()})
    env['PIANO_TEST_NO_REAL_DEVICE'] = '1'
    env.pop('K27_KERNEL', None)
    subprocess.run(['bash', 'tooling/k27/build-native-piano-backlight.sh'], cwd=REPO, env=env, check=True)


def main():
    os.umask(0o077)
    root = Path(os.getenv('PIANO_DEV_HOME', Path.home() / 'piano-dev')).expanduser().resolve()
    if root.is_relative_to(REPO):
        raise SystemExit('Set PIANO_DEV_HOME outside the checkout')
    root.mkdir(parents=True, exist_ok=True)
    pins = json.loads(LOCK.read_text())
    store = os.getenv('PIANO_STORE') or getpass.getpass('Inputs folder or forwarded URL (hidden): ')
    owner = os.getenv('PIANO_OWNER')
    if owner is None:
        owner = getpass.getpass('Private folder or development Mac scp source (empty for build only): ')
    tools = developer_tools()
    print(f'Verifying {len(pins)} inputs against pins/inputs.lock', flush=True)
    dest = root / 'inputs' / hashlib.sha256(LOCK.read_bytes()).hexdigest()
    with tempfile.TemporaryDirectory(dir=root) as tmp:
        fresh = Path(tmp) / 'verified'
        fetch(store, fresh, pins)
        dest.parent.mkdir(exist_ok=True)
        if dest.exists():
            dest.rename(Path(tmp) / 'old')
        fresh.rename(dest)
    print('Preparing pinned public sources and Rust', flush=True)
    upstreams(root / 'sources')
    site = settings(root, dest, pins, tools)
    add_owner(site, owner, root)
    self_test(site)
    configure(site, Path.home() / '.config/piano')
    print('PianoBacklight passed. Run: source ~/.config/piano/build.env')
    if not site.get('pads'):
        print('Build only. Supply the private site and installed kit before packaging an update.')


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(f'Bootstrap failed: {type(error).__name__} ({getattr(error, "strerror", None) or "check inputs and local settings"})')
