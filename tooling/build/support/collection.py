#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tools/build-support/collection.py. That the
# collection is linked from the module list, from kept objects and without a compiler, is its; the linker and its checks are this
# repository's (tooling/kc, tooling/k27).
"""Link the native kexts with the kernel and Apple's collection, and check the result."""
import json
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[2]
STEM = 'kernelcollection'
FILES = (f'{STEM}.bin', f'{STEM}.natives.json', f'{STEM}.log', f'{STEM}.nm', f'{STEM}.sha256', 'plugin-name.txt')


def board():
    return runpy.run_path(str(REPO / 'tooling/build/board.py'))


def link_descriptors(copy, kernel, collection, names, env, extra=()):
    """The collection of NAMES and the descriptors EXTRA, from the objects in COPY/out/native-kexts, with the steps and checks of
    tooling/k27/build-native-image.sh."""
    env = {**env, 'NATIVE': ''}
    if nm := sys.platform == 'linux' and shutil.which('llvm-nm'):
        env.setdefault('LLVM_NM', nm)
    tools = copy / 'tooling/k27'

    def run(*command, **kwargs):
        subprocess.run([str(a) for a in command], check=True, cwd=copy, env=env, **kwargs)

    python = (sys.executable, '-B')
    run(*python, tools / 'render-native-kexts.py', '--repo', copy, '--out-root', copy / 'out', '--', *names)
    rendered = copy / 'out/k27/kext'
    linked = {*names, *(Path(path).stem for path in extra)}
    host = any(name.startswith('PianoUsbHostStack') for name in linked)
    bluetooth = rendered / 'PianoBluetooth.json'
    if host and 'PianoBluetooth' in names:
        # The USB host stack owns the shared consumer libraries, with their own personalities and gates: Bluetooth keeps its family.
        spec = json.loads(bluetooth.read_text())
        spec['patch_personalities'] = {name: value for name, value in spec.get('patch_personalities', {}).items()
                                       if name == 'com.apple.iokit.IOBluetoothFamily'}
        bluetooth.write_text(json.dumps(spec, indent=2) + '\n')
    try:
        run('bash', copy / 'tooling/kc/build-kc-k27.sh', kernel, collection, *(rendered / f'{name}.json' for name in names), *extra)
        plugin = collection.with_name('plugin-name.txt')
        if 'PianoA830' in linked:
            # IOGPU reads these exact personality properties from the finished collection.
            with plugin.open('w') as stream:
                run(*python, tools / 'plugin-name.py', '--kc', collection, '--bundle', stdout=stream)
        else:
            plugin.write_text('')
        if 'PianoBluetooth' in linked:
            run(*python, tools / 'check-bluetooth-stack.py', collection)
        if host:
            run(*python, tools / 'check-usbhost-stack.py', collection)
    except subprocess.CalledProcessError:
        collection.unlink(missing_ok=True)   # a collection a check refused is not one to install
        raise


def stage_objects(output, copy, inputs, stamps):
    """The kept objects where the link takes them from, with the vendor images a release leaves out."""
    firmware, groups = runpy.run_path(str(HERE / 'firmware.py')), board()['GROUPS']
    for group, stamp in stamps.items():
        for name in groups[group]['modules']:
            kept, staged = output / 'native-kexts' / name, copy / 'out/native-kexts' / name
            shutil.rmtree(staged, ignore_errors=True)
            shutil.copytree(kept, staged)
            objects = [staged / file for file in json.loads((kept / 'objects.json').read_text())]
            if stamp.endswith('\nprebuilt'):
                objects = firmware['fill_in'](group, name, objects, staged, inputs, copy)
            (staged / 'objects.json').write_text(json.dumps([str(path) for path in objects], indent=1) + '\n')


def link(output, inputs, copy, kernel, stamps, env):
    stage_objects(output, copy, inputs, stamps)
    selected = board()
    if selected['OUTSIDE']:
        # The checks read the list where this repository keeps it.
        drivers = [name for name in selected['MODULES'] if name not in selected['STACK']]
        (copy / 'configs/k27-native-kexts.txt').write_text('\n'.join(drivers) + '\n')
    env = {**env, 'KC_LINE': 'k273', 'KC_BASE': env['K273_KC'], 'KC_COMPACT_LINKEDIT': '1', 'K27_KERNEL': str(kernel)}
    subprocess.run([sys.executable, '-B', str(copy / 'tooling/k27/check-kext-imports.py'), '--collection', '--prebuilt'],
                   check=True, cwd=copy, env=env)
    directory = output / 'collection'
    shutil.rmtree(directory, ignore_errors=True)
    directory.mkdir()
    link_descriptors(copy, kernel, directory / FILES[0], selected['MODULES'], env)

