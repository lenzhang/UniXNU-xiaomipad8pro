#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The user client in AppleSmc.cpp, compiled unchanged against a small kernel model (smc_client_fixture.cpp.in): output sizes, the
wake port's reference on asynchronous calls, and PianoPower replacing its properties while they are read. Each fault is also put back
into a copy of the source, and the model must report it: a test that cannot fail shows nothing.

usage: test_smc_client.py [AppleSmc.cpp]"""
import os, re, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

HERE = Path(__file__).resolve().parent
PACKAGE = HERE.parent
SOURCE = Path(sys.argv[1]) if len(sys.argv) > 1 else PACKAGE / 'AppleSmc.cpp'


def run(directory, name, text):
    """Build and run one version; the set of check groups that failed."""
    body = re.sub(r'^#include .*$', '', text, flags=re.M)
    fixture = (HERE / 'smc_client_fixture.cpp.in').read_text()
    assert fixture.count('//@APPLE_SMC@') == 1
    source, binary = directory / f'{name}.cpp', directory / name
    source.write_text(fixture.replace('//@APPLE_SMC@', body))
    subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-g',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-I', PACKAGE, source, '-o', binary], check=True)
    done = subprocess.run([binary], capture_output=True, text=True)
    if name == 'product':
        print(done.stdout + done.stderr, end='')
    assert 'smc_client: ' in done.stdout, f'{name}: did not finish\n{done.stdout}{done.stderr}'
    return set(re.findall(r'^FAIL (\w+)', done.stdout, flags=re.M))


def replaced(text, old, new):
    assert old in text, f'the source no longer has: {old}'
    return text.replace(old, new)


def main():
    text = SOURCE.read_text()
    with tempfile.TemporaryDirectory() as t, ThreadPoolExecutor(4) as pool:
        directory = Path(t)
        if failed := run(directory, 'product', text):
            sys.exit(f'test_smc_client: FAIL {sorted(failed)}')
        entry = 'const bool async = args->asyncWakePort != MACH_PORT_NULL;'
        mutants = {   # name: (source with one fault, exactly the groups that must report it)
            'size_kept': (replaced(text, '  args->structureOutputSize = 0;\n', ''), {'sizes'}),
            'async_leak': (replaced(text, entry, 'const bool async = false;'), {'async', 'sizes'}),
            'async_released_twice': (replaced(text, entry, entry + ' if (async) releaseAsyncReference64(args->asyncReference);'), {'async'}),
            'borrowed_property': (replaced(text, 'power->copyProperty(', 'power->getProperty('), {'lifetime'}),
            'property_leak': (replaced(text, 'OSSafeReleaseNULL(o);', '(void)o;'), {'lifetime'}),
        }
        results = pool.map(lambda item: (item[0], item[1][1], run(directory, item[0], item[1][0])), mutants.items())
        for name, expected, failed in results:
            if failed != expected:
                sys.exit(f'test_smc_client: the fault {name} must fail in {sorted(expected)}, got {sorted(failed)}')
    print(f'test_smc_client: PASS, {len(mutants)} put-back faults each reported')


if __name__ == '__main__':
    main()
