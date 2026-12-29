#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Inside the container of Dockerfile: the kernel, the kexts and the collection of one commit, by the pipeline's own functions.

    lane.py COMMIT OUT

OUT becomes a folder a Mac can take over (build-linux): the kernel's cache entry, the part of out/ that pack_collection reads, the
digests of the private inputs, SHA256SUMS. It is private: a collection's firmware may hold a unit owner's settings.
"""
import os
import sys
import time
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from builds import check_native, collection_inputs, ensure_kernel, lane
from image import image
from pipelib import Red, Site, clone_file, commit_of, remove, sha256, write_json

LINKER = Path('/opt/apple-toolchain/bin/aarch64-apple-darwin-ld')
FROM_IMAGE = ('PATH', 'CC', 'CXX', 'LLVM_BIN', 'LLVM_AS', 'LLVM_NM', 'K27_GNU_SED_BIN', 'DEVELOPER_DIR', 'LANG')
# What pack_collection reads of a built checkout.
KEPT = ('k27/kc-k27-native.bin', 'k27/kc-k27-native.natives.json', 'k27/kext/*.json', 'firmware/**/*')


def container_site():
    """The site file with this container's tools: the image says where they are, not the machine that runs it."""
    site = Site()
    site.repo = Path(__file__).resolve().parents[3]      # this checkout; the file still names the one --setup ran in
    site.data['repo'] = str(site.repo)
    site.data.setdefault('env', {}).update({name: os.environ[name] for name in FROM_IMAGE})
    # A Mac's cache keys name the sources, not the compiler. Here a changed image is another compiler: what it replaces must not come back.
    site.cache = site.cache / image().partition(':')[2]
    site.data['kernel_env'].update(LD_CLASSIC=str(LINKER), LD_CLASSIC_SHA256=sha256(LINKER))
    site.jobs = len(os.sched_getaffinity(0)) if hasattr(os, 'sched_getaffinity') else site.jobs
    return site


def write_sums(folder):
    listed = sorted(p for p in folder.rglob('*') if p.is_file() and p.name != 'SHA256SUMS')
    (folder / 'SHA256SUMS').write_text(''.join(f'{sha256(p)}  {p.relative_to(folder).as_posix()}\n' for p in listed))


def collect(site, src, commit, kernel, seconds, out):
    """Lay the finished build of SRC out in OUT."""
    new = out.with_name(out.name + '.new')
    remove(new)
    new.mkdir(parents=True, mode=0o700)
    for path in sorted(kernel.parent.iterdir()):
        clone_file(path, new / 'kernel' / path.name)
    for pattern in KEPT:
        found = [p for p in sorted((src / 'out').glob(pattern)) if p.is_file()]
        if not found:
            raise Red(f'the build left no out/{pattern}')
        for path in found:
            clone_file(path, new / 'out' / path.relative_to(src / 'out'))
    write_json(new / 'build.json', {'commit': commit, 'built_on': f'{os.uname().sysname} {os.uname().machine}', 'seconds': seconds,
                                    'collection_inputs': list(collection_inputs(site))})
    write_sums(new)
    remove(out)
    new.replace(out)


def main():
    rev, out = sys.argv[1], Path(sys.argv[2])
    site = container_site()
    commit = commit_of(site.repo, rev)
    logs = site.work / 'logs' / commit[:9]
    logs.mkdir(parents=True, exist_ok=True)
    seconds, begin = {}, time.time()
    try:
        with site.lock('build'):
            src = site.tree('build', commit)
            kernel, record = ensure_kernel(site, src, commit, logs)
            seconds['kernel'] = round(time.time() - begin)
            # The GPU driver's host tests run its AArch64 instructions: the Mac's half (mac-suites.sh).
            seconds['kexts and collection'] = round(lane(site, src, kernel, logs, PIANO_A830_HOST_TESTS='0'))
            check_native(site, src, logs)
            collect(site, src, commit, kernel, seconds, out)
    except Red as error:
        sys.exit(f'red {commit[:9]}: {error}')
    print(f"built {out} (kernel {record['uuid']}, {time.time() - begin:.0f} s)")


if __name__ == '__main__':
    main()
