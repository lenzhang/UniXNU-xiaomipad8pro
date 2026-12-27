#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run in the composed tree with nice -n 19 python3 tooling/metal/c179/direct/tests/ray-host.py.

Execute the Direct BVH plans/kernels and Metal encoder methods on CPU only.
The DirectCompute slot/batch and DirectDevice size hunks must be applied.
"""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import re
import subprocess as sp
import tempfile

here = Path(__file__).resolve().parent
direct = here.parent
backend = direct.parents[1] / 'direct-a830'
rt = backend / 'rt'

def section(text, start, end):
    i = text.index(start)
    return text[i:text.index(end, i)]

def generate(out):
    # Use the board's existing constants without pulling in generated Mesa headers.
    planner = (rt/'gpu_bvh.cpp').read_text().replace('#include "bvh_layout.hpp"', '''
constexpr size_t AS_RECORD_SIZE = 128, AS_NODE_SIZE = 64;
struct vk_accel_struct_serialization_header { unsigned char bytes[56]; };''')
    as_code = section((rt/'bvh.cpp').read_text(), 'AccelerationStructure::AccelerationStructure(', 'Scene build_scene(')
    (out/'plans.inc').write_text(planner + '''
namespace piano::a830::rt {
struct tu_accel_struct_header { uint32_t prefix[12]; uint64_t compacted_size; uint32_t suffix[18]; };
constexpr size_t header_alignment = 256;
''' + as_code + '}\n')
    # Map Metal address spaces, vector constructors and kernel attributes to
    # Clang CPU equivalents. Preserve the builder's actual indexing and math.
    kernels = (rt/'gpu_bvh_kernels.metal').read_text().split('namespace {', 1)[1]
    kernels = re.sub(r'\[\[.*?\]\]', '', kernels)
    kernels = re.sub(r'\b(device|kernel|constant) ', '', kernels)
    kernels = re.sub(r'const ((?:uint|float)[234]) (\w+)\(', r'const \1 \2 = \1(', kernels)
    kernels = kernels.replace('inv1(r1,', 'inv1 = float4(r1,').replace('inv2(r2,', 'inv2 = float4(r2,')
    kernels = kernels.replace('uint3(clamp((center - lower) / size, 0.0f, 1.0f) * 1023.0f)',
                              '__builtin_convertvector(clamp((center - lower) / size, float3(0), float3(1)) * 1023.0f, uint3)')
    (out/'kernels.inc').write_text('namespace {\n' + kernels)
    device = (direct/'DirectDevice.inc').read_text()
    (out/'answers.inc').write_text(section(device, '- (BOOL)supportsRaytracing ', '- (id<MTLAccelerationStructure>)newAccelerationStructureWithSize:'))
    commands = (direct/'DirectCommands.inc').read_text()
    (out/'binding.inc').write_text(section(commands, '- (void)setAccelerationStructure:', '- (void)setBufferOffset:'))
    (out/'consume.inc').write_text(section(commands, '            if (slot.scene)', '            native::Buffer buffer;'))
    (out/'ready.inc').write_text(section(commands, '    for (const auto& scene : scenes)', '    if (replay)'))
    ray = (direct/'DirectRayTracing.inc').read_text()
    (out/'ray.inc').write_text(ray[:ray.index('static bvh::GpuBvhBuilder& nativeBvhBuilder()')] +
        '''static bvh::GpuBvhBuilder& nativeBvhBuilder() { return builder; }
''' + ray[ray.index('static bvh::GpuBvhBuffer directBuildView'):])
    compute = (direct/'DirectCompute.inc').read_text()
    overlays = []
    for patch in ('frontend.patch', 'frontend-installed.patch'):
        additions = '\n'.join(line[1:] for line in (direct/patch).read_text().splitlines() if line.startswith('+'))
        overlays.append(section(additions, '- (void)setAccelerationStructure:', '\n}') + '\n}\n')
    if overlays[0] != overlays[1]:
        raise ValueError('public and installed ray bindings diverged')
    (out/'setter.inc').write_text(overlays[0])
    (out/'bridge-consume.inc').write_text(section(compute, '                if (slot.acceleration)',
                                                   '                const uint64_t storage ='))
    # Exercise the actual bridge batching and submission callback after the
    # composer hunk. The transport is an in-memory FIFO.
    (out/'batch.inc').write_text(section(compute, 'struct DirectEncoder {', '    piano::direct::FailureReason lastFailureReason') +
        section(compute, '    int append(NmbEncoder', '    int dispatch(NmbEncoder') + '};\n')
    accel = (direct/'DirectAcceleration.inc').read_text()
    (out/'bridge.inc').write_text(accel[:accel.index('static bvh::GpuBvhBuilder& directBvhBuilder()')] +
        '''static bvh::GpuBvhBuilder& directBvhBuilder() { return builder; }
''' + accel[accel.index('@interface NBAccelerationEncoder'):])

with tempfile.TemporaryDirectory(dir=Path.cwd(), prefix='ray-host-') as tmp:
    out = Path(tmp)
    generate(out)
    flags = ['clang++', '-std=c++20', '-fobjc-arc', '-Wall', '-Wextra', '-Werror',
             '-Wno-protocol', '-Wno-objc-protocol-property-synthesis', '-Wno-unused-function',
             '-I', out, '-I', direct, '-I', backend, '-I', rt, '-I', backend.parent/'turnip-a830/frontend']
    def run(mode):
        sp.run(flags + ['-DTEST_'+mode, here/'ray-host.mm', '-framework', 'Foundation',
                        '-framework', 'Metal', '-o', out/mode], check=True)
        sp.run([out/mode], check=True)
    with ThreadPoolExecutor(max_workers=2) as pool:
        list(pool.map(run, ['NAM', 'BRIDGE']))
