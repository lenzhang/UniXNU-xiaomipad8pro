#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host tests of the keyboard cover's authentication (W-434), each built with ASan and UBSan: the QTEE codec, the devauth session with
its read-only RPMB listener, the image reader over a FAT volume, the SHM bridges, the cover's rounds, and the token service itself
(PianoDevauth.cpp, compiled over DevauthKernel.h's stand-ins for the kernel) against a modelled secure world. No vendor file is needed."""
from pathlib import Path
import os
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
KEYBOARD, PACKAGE = HERE.parent, HERE.parents[1]
POWER = PACKAGE / 'PianoPower'
FLAGS = ['-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
         '-I', str(KEYBOARD), '-I', str(POWER), '-I', str(PACKAGE / 'include')]
TESTS = {
    'qcomtee_host.c': [KEYBOARD / 'QcomTeeMsg.c'],
    'devauth_host.c': [KEYBOARD / 'QcomTeeMsg.c', KEYBOARD / 'DevauthSession.c', KEYBOARD / 'DevauthRpmb.c'],
    'devauth_image_host.cpp': [KEYBOARD / 'DevauthImage.c', POWER / 'FatVolume.c', POWER / 'QcomMdt.c'],
    'scm_bridge_host.cpp': [POWER / 'Sm8750Scm.c'],
    'cover_auth_host.cpp': [],
    'devauth_service_host.cpp': [KEYBOARD / 'QcomTeeMsg.c', KEYBOARD / 'DevauthSession.c', KEYBOARD / 'DevauthRpmb.c', KEYBOARD / 'DevauthImage.c', HERE / 'devauth_gpu_scm.c',
                                 POWER / 'FatVolume.c', POWER / 'QcomMdt.c', POWER / 'Sm8750Scm.c'],
}


# The kernel headers PianoDevauth.cpp and PianoScmLock.h include: empty here, DevauthKernel.h stands in for them.
KERNEL_HEADERS = ['IOKit/IOLib.h', 'IOKit/IOBufferMemoryDescriptor.h', 'kern/clock.h', 'kern/thread.h', 'libkern/libkern.h']


# As in the kernel, both copies of Sm8750Scm.c count the wakes in one array.
SHARED_WAKES = '-DSM8750_SCM_SHARED_WAKES'


def compile_one(source, out, extra=()):
    c = source.suffix == '.c'
    tool = [os.environ.get('CC', 'cc'), '-std=c11'] if c else [os.environ.get('CXX', 'c++'), '-std=c++20']
    subprocess.run([*tool, *FLAGS, *extra, '-I', str(out.parent / 'kernel'), '-c', str(source), '-o', str(out)], check=True)
    return str(out)


def main():
    with tempfile.TemporaryDirectory(prefix='piano-devauth.') as tmp:
        for header in KERNEL_HEADERS:
            path = Path(tmp) / 'kernel' / header
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text('')
        for name, sources in TESTS.items():
            objects = [compile_one(s, Path(tmp) / f'{name}.{s.name}.o', [SHARED_WAKES] if 'service' in name else []) for s in [HERE / name, *sources]]
            binary = Path(tmp) / name.replace('.', '-')
            subprocess.run([os.environ.get('CXX', 'c++'), '-fsanitize=address,undefined', *objects, '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True)
    print(f'PASS: {len(TESTS)} host tests of the cover authentication')


if __name__ == '__main__':
    main()
