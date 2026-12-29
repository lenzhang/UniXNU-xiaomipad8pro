# SPDX-License-Identifier: GPL-2.0-or-later
"""On a Mac: what a Linux build needs from Xcode, put into the private inputs store beside the inputs of pins/inputs.lock.

The two SDKs' headers and the outputs of iig, Xcode's DriverKit generator, for this commit's kernel sources. All of it is Apple's: the
repository holds only the digests (pins/linux-inputs.lock), and the store stays on the owner's machines.
"""
import hashlib
import importlib.machinery
import importlib.util
import json
import os
import subprocess
import tarfile
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

HERE = Path(__file__).resolve().parent
LOCK = HERE.parents[2] / 'pins/linux-inputs.lock'
# What the kernel build and libfirehose read of an SDK: C headers, two frameworks' headers, the SDK's own description.
SDK_PARTS = ('SDKSettings.json', 'SDKSettings.plist', 'System/Library/CoreServices/SystemVersion.plist', 'usr/include',
             'System/Library/Frameworks/Kernel.framework', 'System/Library/Frameworks/IOKit.framework')
SDKS = {'iphoneos': 'iPhoneOS.sdk', 'macosx': 'MacOSX.sdk'}
FOLDERS = ('iokit/DriverKit', 'iokit/Tests/TestServices')


def apple_tool():
    loader = importlib.machinery.SourceFileLoader('apple_tool', str(HERE / 'apple-tool'))
    module = importlib.util.module_from_spec(importlib.util.spec_from_loader('apple_tool', loader))
    loader.exec_module(module)
    return module


def xcrun(*args):
    return subprocess.check_output(['xcrun', *args], text=True).strip()


def generate(sources, out, includes):
    """Xcode's iig on SOURCES, each kept below OUT under the key the Linux `iig` looks for."""
    key, sdk = apple_tool().iig_key, xcrun('-sdk', 'iphoneos', '--show-sdk-path')
    flags = [f'-I{folder}' for folder in includes]
    flags += ['-isysroot', sdk, '-x', 'c++', '-std=gnu++2b', '-D__IIG=1', '-DDRIVERKIT_PRIVATE=1', '-DPRIVATE_WIFI_ONLY=1', '-DXNU_PLATFORM_iPhoneOS']

    def one(source):
        kept = out / key(source)
        kept.mkdir(parents=True)
        name = ['--framework-name', 'DriverKit'] if source.parent.name == 'DriverKit' else []
        subprocess.run(['xcrun', '-sdk', 'iphoneos', 'iig', '--def', source, '--header', kept / 'header', '--impl', kept / 'impl', *name, '--', *flags],
                       check=True, capture_output=True)
    with ThreadPoolExecutor(4) as pool:
        list(pool.map(one, sources))


def kernel_sources(xnu):
    return [path for folder in FOLDERS for path in sorted((xnu / folder).glob('*.iig'))]


def run_iig(xnu, out):
    """iig on every .iig file of XNU, called as XNU's two makefiles call it."""
    sources = kernel_sources(xnu)
    generate(sources, out, [xnu / part for part in ('iokit', 'osfmk', 'bsd', 'EXTERNAL_HEADERS')])
    return len(sources)


def add_tree(tar, root, relative, name):
    """ROOT/RELATIVE below NAME: the same bytes for the same files, whoever packs them."""
    def plain(item):
        item.uid = item.gid = item.mtime = 0
        item.uname = item.gname = ''
        item.mode = 0o755 if item.isdir() or item.mode & 0o100 else 0o644
        return item
    paths = [root / relative]
    if paths[0].is_dir() and not paths[0].is_symlink():
        paths += sorted((root / relative).rglob('*'))
    for path in paths:
        if path.is_symlink() or path.is_dir() or path.is_file():
            tar.add(path, f'{name}/{path.relative_to(root)}', recursive=False, filter=plain)


def pack(xnu, store):
    """Write sdk.tar and iig.tar into STORE; returns their lock rows."""
    store.mkdir(mode=0o700, parents=True, exist_ok=True)
    rows = {}
    with tempfile.TemporaryDirectory(dir=store) as tmp:
        made = Path(tmp)
        with tarfile.open(made / 'sdk.tar', 'w') as tar:
            for name, folder in SDKS.items():
                root = Path(xcrun('-sdk', name, '--show-sdk-path')).resolve()
                for part in SDK_PARTS:
                    if (root / part).exists():
                        add_tree(tar, root, part, folder)
        run_iig(xnu, made / 'iig')
        with tarfile.open(made / 'iig.tar', 'w') as tar:
            for kept in sorted((made / 'iig').iterdir()):
                add_tree(tar, made / 'iig', kept.name, '.')
        for name in ('sdk.tar', 'iig.tar'):
            path = made / name
            with path.open('rb') as stream:
                rows[name] = {'size': path.stat().st_size, 'sha256': hashlib.file_digest(stream, 'sha256').hexdigest()}
            path.chmod(0o400)
            os.replace(path, store / rows[name]['sha256'])
    return rows


def write_lock(rows):
    LOCK.write_text(json.dumps(rows, indent=2, sort_keys=True) + '\n')
