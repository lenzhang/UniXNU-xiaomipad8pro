#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""W-648: Unreal Engine's list of GPUs over saved registry nodes: an M5 Pro Mac passes, the tablet as it was does not, the tablet with
what the driver publishes now does.

The new node is the old one plus what the sources say: the superclass of NativeAdrenoGpuPublished and the keys and values of
NativeAdrenoPciIdentity.h, compiled, each only when the driver sets it on that service. Every part is needed: with one left out the
list is empty or the entry incomplete. package/PianoA830/board/tests/test_accelerator_identity.py runs the driver's own start."""
import copy
import json
from pathlib import Path
import re
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[3]
CORE = REPO / 'package/PianoA830/adreno830'
VALUES = r'''
#include "NativeAdrenoPciIdentity.h"
#include <cstdio>
int main()
{
    std::printf("%s\n", NativeAdrenoGpuDeviceTypeKey);
    for (const char byte : NativeAdrenoGpuDeviceType) std::printf("%02x", unsigned(static_cast<unsigned char>(byte)));
    std::printf("\n%s\n%s\n%s\n", NativeAdrenoGpuModelKey, NativeAdrenoGpuModel, NativeAdrenoPciVendorKey);
    for (const uint8_t byte : NativeAdrenoPciLe32(NativeAdrenoPciVendorQualcomm).b) std::printf("%02x", unsigned(byte));
}
'''


def published(temp):
    """(the device's superclass and properties, the accelerator's properties) that the sources add to the old node."""
    (temp / 'values.cpp').write_text(VALUES)
    subprocess.run(['c++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-I', CORE, temp / 'values.cpp', '-o', temp / 'values'], check=True)
    type_key, type_data, model_key, model, vendor_key, vendor = subprocess.run(
        [temp / 'values'], check=True, capture_output=True, text=True).stdout.split('\n')
    shell = (CORE / 'NativeAdrenoPublish.cpp').read_text()
    start = re.search(r'\nbool AGXAccelerator::start\(.*?\n}\n', (REPO / 'package/PianoA830/board/PianoA830.cpp').read_text(), re.S).group()
    macos = re.search(r'#ifdef ADRENO830_MACOS\n(?:(?!#endif|#else).)*typedef (\w+) NativeAdrenoGpuPublishedSuper;', shell, re.S).group(1)
    assert 'class NativeAdrenoGpuPublished : public NativeAdrenoGpuPublishedSuper' in shell
    assert 'OSDefineMetaClassAndStructors(NativeAdrenoGpuPublished,NativeAdrenoGpuPublishedSuper)' in shell
    device = {type_key: {'data': type_data}} if 'service->setProperty(NativeAdrenoGpuDeviceTypeKey,data)' in shell else {}
    accelerator = {}
    if 'setProperty(NativeAdrenoGpuModelKey, NativeAdrenoGpuModel)' in start:
        accelerator[model_key] = model
    if 'setProperty(NativeAdrenoPciVendorKey, data)' in start:
        accelerator[vendor_key] = {'data': vendor}
    return macos, device, accelerator


def main():
    mac, before = (json.loads((HERE / f'{name}.json').read_text()) for name in ('mac-m5pro', 'tablet-v1.3.11'))
    with tempfile.TemporaryDirectory() as temp:
        temp = Path(temp)
        tool = temp / 'unreal-gpu-list'
        subprocess.run(['clang', '-fobjc-arc', '-Wall', '-Wextra', '-Werror', HERE.parent / 'unreal-gpu-list.m', '-framework', 'Foundation',
                        '-framework', 'IOKit', '-framework', 'Metal', '-o', tool], check=True)

        def expect(what, saved, code, *texts):
            (temp / 'nodes.json').write_text(json.dumps(saved))
            result = subprocess.run([tool, '--nodes', temp / 'nodes.json'], capture_output=True, text=True)
            assert result.returncode == code and all(text in result.stdout for text in texts), \
                f'{what}: exit {result.returncode}, expected {code} with {texts}\n{result.stdout}{result.stderr}'
            print(f'ok: {what}')

        superclass, device, accelerator = published(temp)
        now = copy.deepcopy(before)
        node = now['nodes'][0]
        node['classes'].append(superclass)
        node['properties'].update(device)
        node['children'][0]['properties'].update(accelerator)

        expect('a Mac with Apple silicon', mac, 0, 'GPU: Apple M5 Pro, vendor 0x106b', 'PASS: 1 GPU')
        expect('the tablet before W-648', before, 1, 'FAIL: Unreal finds no GPU')
        expect('the tablet now', now, 0, 'GPU: Piano A830 Direct (Apple Metal), vendor 0x5143, plugin NativeAdrenoMetal6',
               "note: the vendor is not Apple's", 'PASS: 1 GPU')

        # Each part alone is not enough. First: the accelerator's keys without the device, which look complete in ioreg.
        for what, change, text in (
                ('only the accelerator\'s keys', lambda n: (n['classes'].remove(superclass), n['properties'].pop('device_type')), 'no GPU'),
                ('another class', lambda n: n['classes'].remove(superclass), 'no GPU'),
                ('no device_type', lambda n: n['properties'].pop('device_type'), 'no GPU'),
                ('device_type as a string', lambda n: n['properties'].update(device_type='sgx'), 'no GPU'),
                ('no plugin name', lambda n: n['children'][0]['properties'].pop('MetalPluginName'), 'no GPU'),
                ('no match category', lambda n: n['children'][0]['properties'].pop('IOMatchCategory'), 'no GPU'),
                ('no vendor', lambda n: n['children'][0]['properties'].pop('vendor-id'), 'no vendor-id of its own'),
                ('no model', lambda n: n['children'][0]['properties'].pop('model'), 'no model of its own'),
                ('another name', lambda n: n['children'][0]['properties'].update(model='Adreno'), "not the Metal device's name"),
                ('another registry ID', lambda n: n['children'][0].update(id=1), 'is not in the list')):
            broken = copy.deepcopy(now)
            change(broken['nodes'][0])
            expect(f'refused: {what}', broken, 1, text)
    print('PASS: unreal-gpu-list: a Mac and the new node pass, the old node and ten incomplete ones do not')


if __name__ == '__main__':
    main()
