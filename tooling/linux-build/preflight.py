#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Origin: adapted from yzddmr6/onepluspad-2pro-macos tools/build-support/preflight.py (BSD-2-Clause-Patent);
# checks and thresholds follow that design, with piano inputs and paths.
"""Check, before any build step starts, everything the volume, trust and ESP stages would otherwise discover one
step at a time: host programs and libraries, Docker, KVM, disk space and the Apple inputs only the user can
download. Every problem is listed at once. The kernel's own list is tooling/pipeline/build-linux --check.

    tooling/linux-build/preflight.py --inputs /path/to/inputs [--output /path/to/build]
        [--platform auto|linux|macos] [--dry-run] [--json]
        [--trust-bundle PATH] [--data-seed PATH]

--platform macos is the dry check for a Mac host: no Docker or KVM is expected, the Apple tools
(hdiutil, xip, aa) are; input digests are verified the same way. --dry-run does not ask the Docker daemon. Exit status 1 when any problem was found.
"""
import argparse
import ctypes
import ctypes.util
import hashlib
import json
import os
import platform
import shutil
import subprocess
import sys
import tomllib
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / 'tooling/pipeline/linux'))
from image import image  # noqa: E402

PIN = tomllib.loads((REPO / 'pins/linux-build.lock.toml').read_text())
GIB = 1 << 30
# A full 27.3 root image plus RAM images and build trees plans about 40 GiB (planning estimate).
FRESH_OUTPUT_GIB = 40
# The build image and its build layers.
DOCKER_GIB = 8

# (program, Debian/Ubuntu package, what calls it on the host)
PROGRAMS_LINUX = [
    ('git', 'git', 'pinned source checkouts'),
    ('patch', 'patch', 'source patch series'),
    ('dpkg-deb', 'dpkg', 'pinned Ubuntu packages (dtc, libfdt)'),
    ('tar', 'tar', 'source archives and the APFS helper VM'),
    ('cpio', 'cpio', 'APFS helper VM initramfs'),
    ('make', 'make', 'APFS tools and module'),
    ('cc', 'gcc', 'APFS tools and the Mach-O inventory scanner'),
    ('gcc-13', 'gcc-13', 'APFS module for the pinned helper kernel'),
    ('file', 'file', 'APFS helper VM and busybox check'),
    ('qemu-system-x86_64', 'qemu-system-x86', 'APFS helper VM'),
    ('mformat', 'mtools', 'ESP image for the RAM images'),
    ('mmd', 'mtools', 'ESP image for the RAM images'),
    ('mcopy', 'mtools', 'ESP image for the RAM images'),
    ('dtc', 'device-tree-compiler', 'piano ADT (dts/piano.dts)'),
    ('docker', 'docker.io', 'the Mach-O scanner is compiled in the build image'),
]
PROGRAMS_MACOS = [
    ('git', 'git', 'pinned source checkouts'),
    ('hdiutil', 'macOS', 'KDK disk image inspection'),
    ('xip', 'macOS', 'Xcode archive signature check'),
    ('aa', 'Apple Archive (macOS)', 'encrypted IPSW members'),
    ('codesign', 'macOS', 'bundle signing'),
]


def library(name):
    try:
        ctypes.CDLL(ctypes.util.find_library(name) or f'lib{name}.so.1')
        return True
    except OSError:
        return False


def free_gib(path):
    path = Path(path)
    while not path.exists():
        path = path.parent
    stat = os.statvfs(path)
    return stat.f_bavail * stat.f_frsize / GIB, path


def digest(path):
    with Path(path).open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def static_busybox():
    busybox = shutil.which('busybox')
    if busybox and shutil.which('file') and 'statically linked' in subprocess.run(
            ['file', '-L', busybox], capture_output=True, text=True).stdout:
        return busybox
    return None


def apple_inputs(inputs):
    """The pinned Apple inputs: what is missing, and what is present but not the pinned file."""
    problems = []
    for entry in PIN['apple_input']:
        if 'member' in entry:
            path = inputs / 'apple' / entry['build'] / Path(entry['member']).name
            source = f'the {entry["build"]} IPSW (Apple input; decrypt .aea members with tooling/linux-build/apple_aea.py)'
            if not path.is_file():
                problems.append(('input', f'{path} missing: take {entry["member"]} from {source}'))
            elif digest(path) != entry['sha256']:
                problems.append(('input', f'{path} differs from the pinned SHA-256 {entry["sha256"]}; take it again from {source}'))
            continue
        path = inputs / entry['filename']
        if not path.is_file():
            problems.append(('input', f'{entry["filename"]} missing from {inputs}: download {entry["url"]} '
                            '(Apple Developer sign-in) and put it there unchanged'))
        elif digest(path) != entry['sha256']:
            problems.append(('input', f'{path} differs from the pinned SHA-256 {entry["sha256"]}; download it again'))
    return problems


def check(kind, inputs, output, trust_bundle, data_seed, dry_run):
    problems = []
    if kind == 'linux':
        if platform.machine() != 'x86_64':
            problems.append(('host', f'x86_64 Linux is required (the build containers and the KVM helper are '
                            f'amd64); this is {platform.machine()}'))
        if sys.version_info < (3, 12):
            problems.append(('host', f'Python 3.12 or newer is required (tomllib); this is {platform.python_version()}'))
    programs = PROGRAMS_LINUX if kind == 'linux' else PROGRAMS_MACOS
    absent = {}
    for name, package, use in programs:
        if not shutil.which(name):
            absent.setdefault((package, use), []).append(name)
    for (package, use), names in absent.items():
        problems.append(('host', f'{", ".join(names)} not found ({use}; package {package})'))
    if kind == 'linux':
        if shutil.which('tar') and 'GNU tar' not in subprocess.run(['tar', '--version'], capture_output=True,
                                                                   text=True).stdout:
            problems.append(('host', 'tar is not GNU tar (the APFS helper VM copies it to keep owners and hard links)'))
        if not static_busybox():
            problems.append(('host', 'a statically linked busybox is needed (APFS helper VM; '
                            'Debian/Ubuntu package busybox-static)'))
        if not library('elf'):
            problems.append(('host', 'libelf.so.1 not found (objtool of the pinned helper kernel headers; '
                            'Debian/Ubuntu package libelf1t64 or libelf1)'))
        if not os.access('/dev/kvm', os.R_OK | os.W_OK):
            problems.append(('host', '/dev/kvm is missing or not readable and writable by this user '
                            '(APFS helper VM; enable virtualization and add the user to the kvm group)'))
        missing = [e for e in PIN['apple_input'] if 'member' in e
                   and not (inputs / 'apple' / e['build'] / Path(e['member']).name).is_file()]
        encrypted = list(inputs.rglob('*.aea'))
        if missing or encrypted:
            try:
                import cryptography  # noqa: F401  apple_aea.py imports it for the FCS key unwrap
            except ImportError:
                problems.append(('host', 'Python package cryptography not found (downloads and decrypts Apple '
                                f'members such as {missing[0]["member"] if missing else encrypted[0].name}; '
                                'Debian/Ubuntu package python3-cryptography)'))
        if encrypted and not library('lzfse'):
            problems.append(('host', f'liblzfse not found (decrypts LZFSE segments of {len(encrypted)} .aea '
                            'input(s); Debian/Ubuntu package liblzfse1)'))
        docker = shutil.which('docker')
        if not docker:
            problems.append(('host', 'docker not found (the Mach-O scanner is compiled in the build image)'))
        elif not dry_run:
            info = subprocess.run(['docker', 'info', '--format', '{{.DockerRootDir}}'],
                                  capture_output=True, text=True)
            if info.returncode:
                reason = (info.stderr.strip().splitlines() or ['no answer'])[-1]
                problems.append(('host', f'the Docker daemon is not usable by this user: {reason} (start it, '
                                'or add the user to the docker group and log in again)'))
            else:
                root = Path(info.stdout.strip())
                there = subprocess.run(['docker', 'image', 'inspect', image()], capture_output=True).returncode == 0
                if not there and root.is_dir():
                    space, where = free_gib(root)
                    if space < DOCKER_GIB:
                        problems.append(('disk', f'{where} (Docker) has {space:.0f} GiB free; the build '
                                        f'images need about {DOCKER_GIB} GiB'))
    elif not shutil.which('xip') or not shutil.which('aa'):
        problems.append(('host', 'the macOS dry check expects the Apple tools xip and aa; install the '
                        'full Xcode command line tools'))

    problems += apple_inputs(inputs)
    for name, path in (('trust bundle', trust_bundle), ('Data seed', data_seed)):
        if path is None:
            problems.append(('input', f'{name} not supplied: it is a private local input (the 27.0.1 base '
                            'bundle and the installed system\'s Data seed); pass --trust-bundle and --data-seed'))
        elif not Path(path).is_file():
            problems.append(('input', f'{name} file not found: {path}'))

    if output is not None:
        space, where = free_gib(output)
        if space < FRESH_OUTPUT_GIB:
            problems.append(('disk', f'{where} has {space:.0f} GiB free; this build plans about '
                            f'{FRESH_OUTPUT_GIB} GiB'))
    return problems


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--inputs', type=Path, required=True, help='inputs directory (Apple downloads live here)')
    parser.add_argument('--output', type=Path, help='build output directory (checked for free space)')
    parser.add_argument('--platform', choices=('auto', 'linux', 'macos'), default='auto')
    parser.add_argument('--dry-run', action='store_true', help='do not ask the Docker daemon')
    parser.add_argument('--json', action='store_true', help='machine-readable problem list')
    parser.add_argument('--trust-bundle', type=Path, help='the 27.0.1 base trust bundle (private local input)')
    parser.add_argument('--data-seed', type=Path, help='the Data seed (private local input)')
    args = parser.parse_args()
    kind = args.platform if args.platform != 'auto' else ('macos' if sys.platform == 'darwin' else 'linux')
    problems = check(kind, args.inputs.resolve(), args.output, args.trust_bundle, args.data_seed, args.dry_run)
    if args.json:
        print(json.dumps([dict(category=c, problem=p) for c, p in problems], indent=2))
    elif problems:
        for category, problem in problems:
            print(f'{category}: {problem}')
        print(f'{len(problems)} problem(s); fix them all before starting the build')
    else:
        print('preflight: no problems')
    sys.exit(1 if problems else 0)


if __name__ == '__main__':
    main()
