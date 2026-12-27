#!/usr/bin/env python3
"""Offline ABI handshake of the native GPU path's Turnip (docs/drivers/gpu-userspace.md §4), on the build Mac, no tablet.

The very libvulkan_freedreno.dylib of out/turnip-a830/NativeAdrenoMetal.bundle (arm64e, built against Adreno830's NativeAdrenoABI.h
v4 by tooling/metal/build-turnip-a830.sh) drives a real Vulkan instance against the host copy of Adreno830's kernel stack:
Adreno830's tests/hostsim/host_gpu_service.cpp with HOSTSIM_GPU=a830 (its real GPU-context bring-up, VM, ring, submit and user-client
code over software SMMU and CP peers, the A830's device facts and the render server's slot-0 window), behind its IOKit shim
(tests/hostsim/host_iokit_shim.cpp, inserted with DYLD_INSERT_LIBRARIES). The shim answers as the tablet's kernel must: the service
the plugin names (TU_DARWIN_SERVICE=AGXAccelerator; the shim's iOS IOAcceleratorES is renamed in a generated copy), open type
the versioned plugin type, every ABI method through the NTNL tunnel of one admitted selector, CPU views through IOConnectMapMemory64. No GPU is
used and no shader runs: the software CP retires every submission at once.

    check-turnip-a830-host.py [--library DYLIB] [--out DIR] [--no-plugin-smoke] [--feedback-regressions]

Runs, each must pass:
  0. shader-cache (the on-disk ir3 cache, frontend 0027/0164): the recipe builds Turnip with -Dshader-cache=enabled and a build id
     of the build's identity (not the VM build's static forty '1', which would serve a stale cache after a compiler change); the
     staged meson build reports shader-cache enabled with that id; the dylib carries Mesa's disk cache (disk_cache_create and
     disk_cache_put, which the disabled build's inline stubs leave out: `nm | grep disk_cache` alone also matches ir3's stubs) and
     the id as built. The cache directory the process gives it is tooling/metal/turnip-a830/test-cache-fallback-host.sh's.
  1. vulkan_smoke (Adreno830 tests/hostsim/vulkan_smoke.c): instance, the one physical device (Adreno 830, chip 0x44050001),
     memory types, vkCreateDevice, a 1 MiB host-visible BO mapped through the kernel's descriptor, a fill submitted and its fence
     retired, every kernel object gone after vkDestroyDevice. Twice: with the Mac's 16 KiB pages and with the tablet's 4 KiB
     (HOSTSIM_PAGE_SIZE=4096, so the GPU address layout is the tablet's).
     Then the kernel's raytracing flag: HOSTSIM_RT=1 makes the hostsim publish NativeAdrenoDeviceRaytracing in the A830's device
     facts (the saved SW fuse bit Adreno830Start.cpp sets it from), which Mesa 0001 hands to Turnip's ray query gate. vulkan_smoke-rt
     runs the smoke on that fuse-set device; raytracing-fuse-off and raytracing-fuse-on run a generated probe (the instance and the
     one physical device, as the smoke opens them) that prints the device name and the device's extensions: unset, the name ends in
     " (raytracing disabled)" and VK_KHR_acceleration_structure, VK_KHR_ray_query and VK_KHR_ray_tracing_maintenance1 are not
     listed; with the knob, no suffix and all three listed. This is the pad's path (kernel flag to Turnip gate) read on the host.
     What the Metal runtime then enables over that device is test-capability-truth-host.py's HOSTSIM_RT row.
  2. deferred_bo (tests/hostsim/deferred_bo.cpp): BOs freed while a fence is pending, and kernel refusals of each kind (busy,
     fence, free, lease, view and map-cleanup errors), with the BO cache off so that every free reaches the kernel. Two of the
     test's expectations are the 13T Turnip's policies, not the ABI's, and this Turnip (the VM-era build's, proven in the VM) has others:
     - its BO cache keeps a freed small BO (TU_DARWIN_BO_CACHE_SMALL_MB) instead of freeing it, so mode "normal" runs cache off;
     - its deferred-free queue grows without waiting for the GPU up to Mesa 0028's caps (1024 records, 256 MiB), where the 13T's
       waits at 256 entries: mode "pressure" must stop exactly at the test's "peer.forced" requirement (the 257th free did not wait),
       which is checked as such; modes "bounded" (TU_DARWIN_RETIRE_CAP=8) and "bounded-bytes" (TU_DARWIN_RETIRE_PENDING_MB=1) queue
       that many frees behind a pending fence without a wait, and the next free waits for the oldest record's fence.
  3. plugin_smoke (tests/hostsim/plugin_smoke.cpp over AdrenoMetal's NativeTurnipSmoke.h): a fill, a compute pipeline and a render
     pass built (ir3 compiles them for the A830), submitted and retired. Skipped with --no-plugin-smoke or without glslangValidator.
  4. plugin_host (tooling/metal/turnip-a830/plugin_host.mm): the staged plugin executable itself, frontend and bridge on this Turnip:
     AIR pipelines, compute, a render into an IOSurface, a blit, then a desktop session's extras (a heap, 4x MSAA, a concurrent compute
     encoder, a shared event, 24 panel-sized IOSurfaces churned with no import left behind, an 8192x4096 texture), the per-object
     limit (maxBufferLength equal to it, one byte more refused before the kernel), 16384x16384 BGRA8 textures (own and over an
     IOSurface: made where the limit takes 1 GiB, else refused before the kernel) and 4096x2160 video frames sampled ('444v' as format
     503, '420v' as 500); with 16 KiB and 4 KiB pages, in a small slot's window (HOSTSIM_SLOT=4), and with the device's connection in
     another slot than the enumeration probe's (HOSTSIM_SLOT_REOPEN=5: Turnip 0006 takes the device's own window; without it every
     BoMap is BadArgument, run attend4). Then the same over the kernel as piano's kext builds it (-DADRENO830_MACOS, 2026-11-12: the
     per-object limit is the place's, the VM's 524288 table ranges) with its 48-bit input and places (the render server's 63.5 GiB
     window): plugin_host-macos (the 16384x16384 textures made: a 1 GiB BO and a 1 GiB import), -macos-scatter
     (HOSTSIM_SCATTER=1: every BO one page per span, as outside the BO pool on the tablet: the 1 GiB BO is 262144 table ranges),
     -macos-slot4 (an ordinary client's 10 GiB window, 1 GiB an object).
  5. abort_reporter (tooling/metal/turnip-a830/reporter_host.mm): the plugin's abort reporter on abort(), an uncaught exception and a
     bad access: the process dies with the same signal and says why on stderr first.
Sources are read from this repository's package/PianoA830/adreno830 (or ADRENO830_TREE), ADRENOMETAL_TREE and the kits below, never
changed; everything built goes to out/turnip-a830/hostsim."""
import argparse
import json
import os
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path

D = Path(__file__).resolve().parents[2]
H = Path(os.environ.get('UNIXNU_RESEARCH', D / 'unixnu-research'))
PACKAGE = D / 'package/PianoA830'
A830 = Path(os.environ.get('ADRENO830_TREE', PACKAGE / 'adreno830'))
METAL = Path(os.environ.get('ADRENOMETAL_TREE', H / 'AdrenoMetal'))
SIM = A830 / 'tests/hostsim'
SMMU = Path(os.environ.get('ARMSMMU4K_TREE', PACKAGE / 'kits/ArmSmmu4K'))
PM4 = Path(os.environ.get('ADRENOPM4_TREE', PACKAGE / 'kits/AdrenoPM4'))
ARCH = ['-target', 'arm64e-apple-macos14.0']   # the bundle's Turnip is arm64e: so is every image of the test process
CORE = ['NativeAdrenoMemory', 'NativeAdrenoSmmuMemory', 'NativeAdrenoVm', 'NativeAdrenoRing', 'A830Rings', 'tests/A830HostSched', 'NativeAdrenoSubmit',
        'NativeAdrenoUserClient', 'NativeAdrenoTimer', 'NativeAdrenoSmmuContext', 'NativeAdrenoGpuContext',
        'NativeAdrenoGmuContext', 'NativeAdrenoGmuMemory']
# The device name and the device's extensions of the one physical device, opened as vulkan_smoke.c opens the driver. Generated
# into out/ and compiled like the smoke; the kernel stack is the same shim's.
DEVICE_EXTENSIONS_C = '''/* Generated by tooling/metal/check-turnip-a830-host.py; do not edit. */
#include <dlfcn.h>
#include <stdio.h>
#include <vulkan/vulkan.h>

typedef PFN_vkVoidFunction (*GetProc)(VkInstance, const char *);
#define LOAD(var, name, inst) PFN_##name var = (PFN_##name)get(inst, #name); if (!var) { fprintf(stderr, "missing %s\\n", #name); return 1; }

int main(int argc, char **argv)
{
   void *lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
   if (!lib) { fprintf(stderr, "dlopen: %s\\n", dlerror()); return 1; }
   GetProc get = (GetProc)dlsym(lib, "vk_icdGetInstanceProcAddr");
   if (!get) { fprintf(stderr, "missing vk_icdGetInstanceProcAddr\\n"); return 1; }

   LOAD(createInstance, vkCreateInstance, NULL)
   VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "extensions", .apiVersion = VK_API_VERSION_1_1};
   VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
   VkInstance instance;
   if (createInstance(&ici, NULL, &instance) != VK_SUCCESS) { fprintf(stderr, "vkCreateInstance failed\\n"); return 1; }

   LOAD(enumerate, vkEnumeratePhysicalDevices, instance)
   uint32_t count = 0;
   if (enumerate(instance, &count, NULL) != VK_SUCCESS || count != 1) {
      fprintf(stderr, "expected one physical device, got %u\\n", count); return 1; }
   VkPhysicalDevice phys;
   if (enumerate(instance, &count, &phys) != VK_SUCCESS) { fprintf(stderr, "vkEnumeratePhysicalDevices failed\\n"); return 1; }

   LOAD(getProps, vkGetPhysicalDeviceProperties, instance)
   VkPhysicalDeviceProperties props;
   getProps(phys, &props);
   printf("device: %s (vendor 0x%x device 0x%x)\\n", props.deviceName, props.vendorID, props.deviceID);

   LOAD(extensions, vkEnumerateDeviceExtensionProperties, instance)
   if (extensions(phys, NULL, &count, NULL) != VK_SUCCESS) { fprintf(stderr, "vkEnumerateDeviceExtensionProperties failed\\n"); return 1; }
   VkExtensionProperties listed[1024];
   if (count > 1024) count = 1024;
   if (extensions(phys, NULL, &count, listed) != VK_SUCCESS) { fprintf(stderr, "vkEnumerateDeviceExtensionProperties failed\\n"); return 1; }
   for (uint32_t i = 0; i < count; i++) printf("extension: %s\\n", listed[i].extensionName);
   return 0;
}
'''
RT_SUFFIX = ' (raytracing disabled)'
RT_EXTENSIONS = ('VK_KHR_acceleration_structure', 'VK_KHR_ray_query', 'VK_KHR_ray_tracing_maintenance1')


def run(command, **kw):
    result = subprocess.run([str(c) for c in command], capture_output=True, text=True, **kw)
    if result.returncode:
        raise SystemExit(f'{" ".join(str(c) for c in command)[:300]}\n{(result.stdout + result.stderr)[-4000:]}')
    return result


def stale(out, *inputs):
    return not out.exists() or any(Path(i).stat().st_mtime > out.stat().st_mtime for i in inputs)


def check_patch_series():
    patches = sorted((D / 'tooling/metal/turnip-a830/mesa').glob('*.patch'))
    numbers = [int(path.name[:4]) for path in patches]
    duplicates = sorted({number for number in numbers if numbers.count(number) > 1})
    if duplicates:
        raise SystemExit(f'duplicate Mesa patch number(s): {duplicates}')
    required = set(range(1, 20)) | set(range(21, 35))
    if missing := sorted(required.difference(numbers)):
        raise SystemExit(f'missing Mesa patch number(s): {missing}')
    print(f'PASS patch-series: {len(numbers)} unique patches including 0001-0019 and 0021-0034')


# Mesa's disk cache functions, defined only when it is compiled in (disk_cache.h has inline stubs without it).
DISK_CACHE_SYMBOLS = ('_disk_cache_create', '_disk_cache_put', '_disk_cache_get')
STATIC_BUILD_ID = '1' * 40   # the VM build's placeholder: the same for every compiler


def check_shader_cache(stage, library):
    """Turnip's on-disk shader cache is built in and keyed on the build, not on a placeholder (ANALYSIS fn-rea-ws-bo-pool-preempt-1214,
    item (c)). Fails before the pre-change build's options (shader-cache=disabled, the static build id) as well as its dylib."""
    problems = []
    script = (D / 'tooling/metal/build-turnip-a830.sh').read_text()
    if '-Dshader-cache=enabled' not in script or '-Dshader-cache=disabled' in script:
        problems.append('build-turnip-a830.sh does not build with -Dshader-cache=enabled')
    if "printf '1%.0s'" in script or '-Dtu-build-id=$BUILD_ID' not in script:
        problems.append('build-turnip-a830.sh keys the cache on a static tu-build-id (want -Dtu-build-id=$BUILD_ID, from the build)')
    options_file = stage / 'build/meson-info/intro-buildoptions.json'
    build_id = None
    try:
        options = {o['name']: o['value'] for o in json.loads(options_file.read_text())}
    except (OSError, ValueError, KeyError):
        problems.append(f'{options_file}: no meson build options (build it first: tooling/metal/build-turnip-a830.sh)')
        options = {}
    if options:
        if options.get('shader-cache') != 'enabled':
            problems.append(f"the staged meson build has shader-cache={options.get('shader-cache')!r}, not 'enabled'")
        build_id = options.get('tu-build-id', '')
        if not re.fullmatch(r'[0-9a-f]{40}', build_id) or build_id == STATIC_BUILD_ID:
            problems.append(f'the staged meson build has tu-build-id={build_id!r}: not a 40-digit id of the build, or the static placeholder')
    symbols = run(['nm', '-m', library]).stdout
    missing = [name for name in DISK_CACHE_SYMBOLS if not re.search(rf' {re.escape(name)}$', symbols, re.M)]
    if missing:
        problems.append(f'{library.name} lacks Mesa disk cache symbols {missing} (built with shader-cache=disabled?)')
    # The id is folded to bytes at compile time (the hex text is not kept, and the compiler splits the last four off the first sixteen),
    # so look for the first 16 of its 20 bytes.
    if build_id and re.fullmatch(r'[0-9a-f]{40}', build_id) and bytes.fromhex(build_id)[:16] not in library.read_bytes():
        problems.append(f'{library.name} does not carry the staged build\'s tu-build-id {build_id}: not the library that build made')
    if problems:
        raise SystemExit('FAIL shader-cache:\n  ' + '\n  '.join(problems))
    print(f'PASS shader-cache: Turnip built with shader-cache=enabled, tu-build-id {build_id}, disk cache symbols linked in')


def compile_one(source, obj, flags, extra=()):
    if stale(obj, source, *extra):
        compiler = 'clang' if source.suffix == '.c' else 'clang++'
        std = '-std=c11' if source.suffix == '.c' else '-std=c++23'
        run(['xcrun', compiler, *ARCH, std, '-O1', '-fPIC', *flags, '-c', source, '-o', obj])
    return obj


def spirv_words(path):
    data = path.read_bytes()
    return struct.unpack('<%dI' % (len(data) // 4), data)


def smoke_shaders(out):
    """NativeTurnipShaders.h as UniXNU's gen-turnip-smoke-shaders.py writes it, with glslangValidator (glslc is not installed here)."""
    shaders = sorted((METAL / 'shaders').glob('smoke_*'))
    if not shaders or not shutil.which('glslangValidator'):
        return None
    lines = ['// Generated by tooling/metal/check-turnip-a830-host.py from AdrenoMetal shaders/smoke_*; do not edit.', '#pragma once',
             '#include <stdint.h>']
    for source in shaders:
        spv = out / (source.name + '.spv')
        run(['glslangValidator', '--target-env', 'vulkan1.1', '-Os', '-o', spv, source])
        if shutil.which('spirv-val'):
            run(['spirv-val', '--target-env', 'vulkan1.1', spv])
        words = spirv_words(spv)
        lines.append('static const uint32_t kSpv_%s[] = {' % source.name.replace('.', '_'))
        lines += ['    ' + ', '.join('0x%08x' % w for w in words[i:i + 8]) + ',' for i in range(0, len(words), 8)]
        lines.append('};')
    header = out / 'NativeTurnipShaders.h'
    header.write_text('\n'.join(lines) + '\n')
    return header


def feedback_packet_test(stage, out):
    """Compile the staged Mesa functions with a command-stream recorder."""
    vulkan = stage / 'mesa/src/freedreno/vulkan'
    cmd = (vulkan / 'tu_cmd_buffer.cc').read_text()
    functions = {
        'tu_util.h': ['tu_get_fb_drain_policy'],
        'tu_pass.cc': ['tu_subpass_has_ordered_color_feedback'],
        'tu_cmd_buffer.cc': ['tu_flush_dynamic_input_attachments', 'tu_draw_reads_own_attachments',
                             'tu_draw_input_read_bytes_per_sample', 'tu_can_skip_fb_drain', 'tu_sysmem_feedback_flush',
                             'tu_draw_fb_drain'],
    }

    def extract(pattern, source):
        match = re.search(pattern, source, re.M)
        if not match:
            raise SystemExit(f'staged Mesa feedback packet fixture cannot find {pattern}')
        return match[0]

    header = out / 'feedback_packets_mesa.h'
    definitions = [extract(r'^enum tu_fb_drain_policy \{[^}]+\};', (vulkan / 'tu_util.h').read_text())]
    for name, symbols in functions.items():
        source = (vulkan / name).read_text()
        for symbol in symbols:
            definitions.append(extract(r'^(?:template <chip CHIP>\n)?static (?:inline )?[^\n]+\n'
                                       rf'{symbol}\([^{{]+\{{[\s\S]*?^\}}', source))
    draw = extract(r'^   if \(cmd->state.dirty & TU_CMD_DIRTY_FS\)\n'
                   r'      tu_flush_dynamic_input_attachments\(cmd\);\s+'
                   r'   tu_emit_cache_flush_renderpass<CHIP>\(cmd\);\s+'
                   r'   tu_draw_fb_drain<CHIP>\(cmd, cs\);', cmd)
    definitions.append('template <chip CHIP>\nvoid record_draw(tu_cmd_buffer *cmd, tu_cs *cs)\n{\n' + draw + '\n}')
    header.write_text('\n\n'.join(definitions) + '\n')
    fixture = D / 'tooling/metal/turnip-a830/feedback_packets.cpp'
    binary = out / 'feedback_packets'
    run(['xcrun', 'clang++', *ARCH, '-std=c++17', '-Wall', '-Wextra', '-Werror',
         '-I', stage / 'mesa/include', '-I', out, fixture, '-o', binary])
    print(run([binary]).stdout.strip())


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--stage', type=Path, default=D / 'out/turnip-a830', help='staged bundle, ABI and Mesa headers')
    p.add_argument('--library', type=Path)
    p.add_argument('--out', type=Path, default=D / 'out/turnip-a830/hostsim')
    p.add_argument('--no-plugin-smoke', action='store_true')
    p.add_argument('--bridge-regressions', action='store_true', help='test sustained/reset and drawable paths with the latest patches')
    p.add_argument('--feedback-regressions', action='store_true',
                   help='check patch 0017 packet recording and device policy with the staged Mesa')
    a = p.parse_args()
    check_patch_series()
    bundle_name = subprocess.check_output(['python3', str(D / 'tooling/k27/plugin-name.py'), '--header',
                                           str(A830 / 'NativeAdrenoABI.h'), '--bundle'], text=True).strip()
    library = (a.library or a.stage / bundle_name / 'Contents/MacOS/libvulkan_freedreno.dylib').resolve()
    if not library.is_file():
        raise SystemExit(f'{library}: build it first (tooling/metal/build-turnip-a830.sh)')
    check_shader_cache(a.stage, library)
    out = a.out
    out.mkdir(parents=True, exist_ok=True)
    if a.feedback_regressions:
        feedback_packet_test(a.stage, out)
    vulkan = a.stage / 'mesa/include'   # Khronos headers as Mesa ships them
    abi = a.stage / 'abi'               # the ABI Turnip was built with (the kernel header + compat)
    paged = PACKAGE / 'kits/ArmSmmu4K'
    kit_sources = [SMMU / f'{s}.c' for s in ('ArmSmmu4KContext', 'ArmSmmu4KProgram', 'ArmSmmu4KLive',
                                           'ArmSmmu4KStreams', 'ArmSmmu4KMmio', 'ArmSmmu4K')] + [
        paged / 'ArmSmmu4KPaged.c', PM4 / 'AdrenoPM4.c']

    # Host doubles of the kernel headers, as Adreno830's tests/run-host-tests.py makes them.
    includes = out / 'host-include'
    for name in ('IOKit/IOTypes.h', 'IOKit/IOReturn.h', 'IOKit/IOBufferMemoryDescriptor.h', 'IOKit/IOLib.h', 'kern/task.h'):
        (includes / name).parent.mkdir(parents=True, exist_ok=True)
        (includes / name).write_text('#include "XnuMemoryFixture.h"\n')
    (includes / 'kern/clock.h').write_text('#include "Adreno830HostClock.h"\n')
    kernel_flags = ['-DADRENO830_HOST_TEST', '-I', includes, '-I', A830 / 'tests', '-I', A830, '-I', SMMU, '-I', paged, '-I', PM4,
                    '-I', A830 / 'platform/sm8750']
    kit_headers = sorted(set(SMMU.glob('*.h')) | set(paged.glob('*.h')) | set(PM4.glob('*.h')))
    kits = [compile_one(s, out / f'{s.stem}.o', ['-I', SMMU], kit_headers) for s in kit_sources]
    headers = sorted(A830.glob('*.h')) + kit_headers
    objects = kits + [compile_one(A830 / f'{n}.cpp', out / f'{Path(n).name}.o', kernel_flags, headers) for n in CORE]
    objects.append(compile_one(SIM / 'host_gpu_service.cpp', out / 'host_gpu_service.o', kernel_flags, headers))
    # The same kernel core as piano's kext builds it (-DADRENO830_MACOS: macOS's per-object limit, window table and VM capacity), into
    # out/turnip-a830/hostsim/macos, for the macOS runs of section 4.
    macos_out = out / 'macos'
    macos_out.mkdir(exist_ok=True)
    macos_flags = kernel_flags + ['-DADRENO830_MACOS']
    macos_objects = kits + [compile_one(A830 / f'{n}.cpp', macos_out / f'{Path(n).name}.o', macos_flags, headers) for n in CORE]
    macos_objects.append(compile_one(SIM / 'host_gpu_service.cpp', macos_out / 'host_gpu_service.o', macos_flags, headers))
    # The shim, answering the macOS plugin's service name as the iOS one: a generated copy, the source stays as it is.
    shim_source = out / 'host_iokit_shim.cpp'
    text = (SIM / 'host_iokit_shim.cpp').read_text()
    renamed = text.replace('if(!strcmp(name,"IOAcceleratorES"))',
                           'if(!strcmp(name,"IOAcceleratorES") || !strcmp(name,"AGXAccelerator"))')
    if renamed == text:
        raise SystemExit(f'{SIM}/host_iokit_shim.cpp: the IOAcceleratorES match is not where it was; update this check')
    if not shim_source.exists() or shim_source.read_text() != renamed:
        shim_source.write_text(renamed)
    shim_obj = out / 'host_iokit_shim.o'
    if stale(shim_obj, shim_source):
        run(['xcrun', 'clang++', *ARCH, '-std=c++17', '-O1', '-fPIC', '-I', SIM, '-c', shim_source, '-o', shim_obj])
    shim = out / 'libhostiokit.dylib'
    if stale(shim, shim_obj, *objects):
        run(['xcrun', 'clang++', *ARCH, '-dynamiclib', '-o', shim, shim_obj, *objects, '-framework', 'IOKit',
             '-framework', 'CoreFoundation'])
    macos_shim = macos_out / 'libhostiokit.dylib'
    if stale(macos_shim, shim_obj, *macos_objects):
        run(['xcrun', 'clang++', *ARCH, '-dynamiclib', '-o', macos_shim, shim_obj, *macos_objects, '-framework', 'IOKit',
             '-framework', 'CoreFoundation'])
    smoke = out / 'vulkan_smoke'
    if stale(smoke, SIM / 'vulkan_smoke.c'):
        run(['xcrun', 'clang', *ARCH, '-std=c11', '-O1', '-I', vulkan, SIM / 'vulkan_smoke.c', '-o', smoke])
    # The device's name and extensions for the hostsim's HOSTSIM_RT rows (section 1).
    extensions_source = out / 'device_extensions.c'
    if not extensions_source.exists() or extensions_source.read_text() != DEVICE_EXTENSIONS_C:
        extensions_source.write_text(DEVICE_EXTENSIONS_C)
    extensions = out / 'device_extensions'
    if stale(extensions, extensions_source):
        run(['xcrun', 'clang', *ARCH, '-std=c11', '-O1', '-Wall', '-Werror', '-I', vulkan, extensions_source, '-o', extensions])
    def compile_deferred(name, *flags):
        binary = out / name
        source = SIM / 'deferred_bo.cpp'
        if stale(binary, source, abi / 'NativeAdrenoABI.kernel.h'):
            run(['xcrun', 'clang++', *ARCH, '-std=c++23', '-O1', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
                 *flags, '-I', vulkan, '-I', abi, source, '-o', binary])
        return binary

    deferred_native = compile_deferred('deferred_bo')
    deferred = (compile_deferred('deferred_bo_sanitized', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all')
                if a.bridge_regressions else deferred_native)

    env = dict(os.environ, DYLD_INSERT_LIBRARIES=str(shim), HOSTSIM_GPU='a830', TU_DARWIN_SERVICE='AGXAccelerator', MESA_LOG='')
    for key in [k for k in env if k.startswith(('TU_DEBUG', 'TU_DARWIN_VIRTGPU', 'HOSTSIM_STALL', 'HOSTSIM_FAIL',
                                                'HOSTSIM_FENCE_START', 'HOSTSIM_SHORT_'))]:
        env.pop(key)
    env.pop('HOSTSIM_RT', None)   # the caller's knob stays out: only the rows below set it
    failures = []

    def check(label, command, extra_env, verdict):
        result = subprocess.run([str(c) for c in command], env=dict(env, **extra_env), capture_output=True, text=True, timeout=600)
        log = out / f'{label}.log'
        log.write_text(result.stdout + result.stderr)
        ok, line = verdict(result)
        print(f'{"PASS" if ok else "FAIL"} {label}: {line}')
        if not ok:
            failures.append(f'{label}: exit {result.returncode}, see {log}\n{(result.stdout + result.stderr)[-2500:]}')

    def smoke_verdict(result, gpu='830'):
        lines = result.stdout.splitlines()
        device = next((l for l in lines if l.startswith('device: ')), 'no device line')
        ok = result.returncode == 0 and 'PASS' in lines and 'Adreno' in device and gpu in device
        return ok, f'{device}; ' + '; '.join(l for l in lines if l.startswith(('fill-buffer', 'device destroyed')))

    check('vulkan_smoke-16k', [smoke, library], {}, smoke_verdict)
    check('vulkan_smoke-4k', [smoke, library], {'HOSTSIM_PAGE_SIZE': '4096'}, smoke_verdict)

    # The kernel's raytracing flag to Turnip's ray query gate (Mesa 0001 reads it off the device facts' flags): the hostsim's
    # HOSTSIM_RT knob is the fuse bit the kernel saved. Unset, the device is the fused-out A830 of the pads before the fuse fix.
    def smoke_rt_verdict(result):
        ok, line = smoke_verdict(result)
        return (ok and RT_SUFFIX not in line,
                line + (f'; fuse set: the name carries no "{RT_SUFFIX}"' if RT_SUFFIX not in line
                        else f'; the name still carries "{RT_SUFFIX}"'))

    def fuse_verdict(fused):
        def verdict(result):
            lines = result.stdout.splitlines()
            device = next((l for l in lines if l.startswith('device: ')), 'no device line')
            listed = {l[len('extension: '):] for l in lines if l.startswith('extension: ')}
            wrong = [name for name in RT_EXTENSIONS if (name in listed) != fused]
            ok = result.returncode == 0 and bool(listed) and (RT_SUFFIX in device) != fused and not wrong
            names = ' '.join(RT_EXTENSIONS)
            if not ok:
                return False, (f'{device}; {len(listed)} extensions listed; {"missing" if fused else "unexpected"}: '
                               f'{" ".join(wrong) or "none"}; "{RT_SUFFIX}" {"in" if RT_SUFFIX in device else "not in"} the name')
            if fused:
                return True, f'{device}; fuse set: {len(listed)} extensions listed, {names} among them'
            return True, (f'{device}; fuse clear: {len(listed)} extensions listed, {names} not among them, '
                          f'the name carries "{RT_SUFFIX}"')
        return verdict

    check('vulkan_smoke-rt', [smoke, library], {'HOSTSIM_RT': '1'}, smoke_rt_verdict)
    check('raytracing-fuse-off', [extensions, library], {}, fuse_verdict(False))
    check('raytracing-fuse-on', [extensions, library], {'HOSTSIM_RT': '1'}, fuse_verdict(True))
    if a.feedback_regressions:
        for label, flags, gpu, policy in (
            ('default', '', '830', 'default'),
            ('a830fbcoherent', 'a830fbcoherent', '830', 'a830fbcoherent'),
            ('fbflushall', 'a830fbcoherent,fbflushall', '830', 'fbflushall'),
            ('nofbflush', 'a830fbcoherent,fbflushall,nofbflush', '830', 'nofbflush'),
            ('non-a830', 'a830fbcoherent', '740', 'default'),
        ):
            chip, eligible = ('0x44050001', 1) if gpu == '830' else ('0x43050a01', 0)
            expected = f'policy={policy} transport=native chip={chip} eligible_device={eligible}'

            def feedback_verdict(result, gpu=gpu, expected=expected):
                ok, line = smoke_verdict(result, gpu)
                logged = any('0007 fb-drain pid=' in entry and entry.endswith(expected)
                             for entry in result.stderr.splitlines())
                return ok and logged, expected if logged else f'{line}; missing {expected}'

            check(f'feedback-policy-{label}', [smoke, library],
                  {'TU_DEBUG': ','.join(filter(None, ('a830fbtrace', flags))), 'HOSTSIM_GPU': f'a{gpu}',
                   'MESA_LOG_LEVEL': 'info'}, feedback_verdict)
    deferred_modes = ['normal', 'busy', 'fence-error', 'free-error', 'lease-error', 'view-error', 'map-cleanup-error']
    if a.bridge_regressions:
        deferred_modes.extend(['short-view', 'short-reply'])
    def deferred_verdict(result):
        lines = [l for l in result.stdout.splitlines() if l.startswith('PASS:')]
        return result.returncode == 0 and bool(lines), lines[0] if lines else 'no PASS line'

    def sub_stream_verdict(result):
        _, start, recording = result.stderr.partition('start sub-stream\n')
        recording, end, _ = recording.partition('end sub-stream\n')
        kib = [int(size) // 1024 for size in re.findall(r'^hostgpu alloc (\d+) -> 0 ', recording, re.M)]
        return result.returncode == 0 and bool(start and end) and kib == [8, 32, 64, 128, 256, 512], f'BO sizes in KiB {kib}'

    check('sub-stream-growth', [deferred_native, library, 'sub-stream-growth'],
          {'HOSTSIM_PAGE_SIZE': '4096', 'HOSTSIM_TRACE': '1', 'TU_DARWIN_BO_CACHE': '0'}, sub_stream_verdict)

    for mode in deferred_modes:
        check(f'deferred_bo-{mode}', [deferred, library, mode], {'TU_DARWIN_RETIRE_TRACE': '1', 'TU_DARWIN_BO_CACHE': '0'},
              deferred_verdict)
    if a.bridge_regressions:
        def map_readiness_verdict(result):
            passed, reason = deferred_verdict(result)
            pressure = "capacity recovery requested" in result.stderr
            return passed and not pressure, "map readiness incorrectly requested capacity recovery" if pressure else reason
        check('deferred_bo-map-readiness', [deferred, library, 'map-readiness'],
              {'TU_DARWIN_BO_CACHE': '0'}, map_readiness_verdict)
        for label, start in [('upper-half', '0x7ffffff0'), ('rollover', '0xffffff80')]:
            check(f'deferred_bo-sustained-reset-{label}', [deferred, library, 'sustained-reset'],
                  {'TU_DARWIN_BO_CACHE': '0', 'HOSTSIM_FENCE_START': start}, deferred_verdict)

    def growth_verdict(result):
        # 256 frees under a pending fence: none reached the kernel (the test's own checks up to there); the 257th did not wait for
        # the GPU either, the one requirement of the 13T's bounded queue this Turnip does not have.
        stopped = [l for l in result.stderr.splitlines() if l.startswith('FAIL line')]
        ok = result.returncode == 1 and len(stopped) == 1 and stopped[0].endswith('peer.forced.load()')
        return ok, ('257 frees queued under a pending fence, none reached the kernel, the last without a GPU wait (the queue grows: '
                    'the VM-era Turnip\'s policy)' if ok else (stopped[0] if stopped else f'exit {result.returncode}'))
    check('deferred_bo-pressure', [deferred, library, 'pressure'], {'TU_DARWIN_RETIRE_TRACE': '1', 'TU_DARWIN_BO_CACHE': '0'},
          growth_verdict)

    # UniXNU-piano (Mesa 0028, bounded deferral; the review's P1.1): the deferred queue's caps through the real driver. Behind a pending
    # fence TU_DARWIN_RETIRE_CAP records (or TU_DARWIN_RETIRE_PENDING_MB of BOs) queue without a wait; the next free waits for the
    # oldest record's fence (the peer's watchdog forces it) and every one is then freed.
    def bounded_verdict(limit):
        def verdict(result):
            passed, reason = deferred_verdict(result)
            wanted = f'{limit} frees queued behind a pending fence without a wait, the next waited'
            return passed and wanted in reason, reason
        return verdict
    check('deferred_bo-bounded', [deferred, library, 'bounded'],
          {'TU_DARWIN_RETIRE_TRACE': '1', 'TU_DARWIN_BO_CACHE': '0', 'TU_DARWIN_RETIRE_CAP': '8'}, bounded_verdict(8))
    check('deferred_bo-bounded-bytes', [deferred, library, 'bounded-bytes'],
          {'TU_DARWIN_RETIRE_TRACE': '1', 'TU_DARWIN_BO_CACHE': '0', 'TU_DARWIN_RETIRE_PENDING_MB': '1'}, bounded_verdict(64))

    # Turnip 0009 logs BoAlloc's wait and outcome. Patch 0012 uses a common
    # capacity recovery message for BoAlloc, imports and mappings.
    def reclaim_verdict(result):
        lines = [l for l in result.stdout.splitlines() if l.startswith('PASS:')]
        recovery = [l for l in result.stderr.splitlines() if 'a BoAlloc found no memory' in l
                    or "capacity recovery requested every GPU process's idle memory" in l]
        made = [l for l in recovery if ' made after ' in l]
        none = [l for l in recovery if 'still none after 5 waits' in l]
        ok = result.returncode == 0 and bool(lines) and bool(made) and bool(none)
        return ok, (f'{lines[0]}; stderr: "{made[0].split("NativeAdreno: ", 1)[-1]}" and the series that failed' if ok
                    else (lines[0] if lines else 'no PASS line') + ('' if made else '; no "made after N waits" line') +
                    ('' if none else '; no "still none" line'))
    check('deferred_bo-no-memory', [deferred, library, 'no-memory'], {}, reclaim_verdict)
    check('deferred_bo-idle-trim', [deferred, library, 'idle-trim'], {'TU_DARWIN_BO_CACHE_AGE_MS': '200'}, deferred_verdict)
    check('deferred_bo-resident-cache', [deferred, library, 'resident-cache'], {}, deferred_verdict)
    check('deferred_bo-busy-eviction', [deferred, library, 'busy-eviction'],
          {'TU_DARWIN_BO_CACHE_SMALL_MB': '1'}, deferred_verdict)

    if not a.no_plugin_smoke:
        header = smoke_shaders(out)
        smoke_h = METAL / 'NativeTurnipSmoke.h'
        if header is None or not smoke_h.is_file():
            print('SKIP plugin_smoke: no glslangValidator or no AdrenoMetal NativeTurnipSmoke.h')
        else:
            plugin = out / 'plugin_smoke'
            if stale(plugin, SIM / 'plugin_smoke.cpp', smoke_h, header):
                run(['xcrun', 'clang++', *ARCH, '-std=c++17', '-O1', '-I', METAL, '-I', vulkan, '-I', out, SIM / 'plugin_smoke.cpp',
                     '-o', plugin])

            def plugin_verdict(result):
                line = next((l for l in result.stdout.splitlines() if l.startswith('stage ')), 'no result line')
                return result.returncode == 0, line
            check('plugin_smoke', [plugin, library], {}, plugin_verdict)

    # 4. The plugin binary itself (tooling/metal/turnip-a830/plugin_host.mm): frontend and bridge over this Turnip.
    executable = library.parent / 'NativeAdrenoMetal'
    if a.bridge_regressions and not executable.is_file():
        raise SystemExit('--bridge-regressions requires the patched NativeAdrenoMetal executable next to the Turnip library')
    if executable.is_file():
        host = out / 'plugin_host'
        source = D / 'tooling/metal/turnip-a830/plugin_host.mm'
        if stale(host, source):
            run(['xcrun', 'clang++', *ARCH, '-fobjc-arc', '-std=c++17', '-O1', '-x', 'objective-c++', source, '-o', host,
                 '-framework', 'Foundation', '-framework', 'Metal', '-framework', 'IOSurface', '-framework', 'CoreVideo',
                 '-framework', 'MetalPerformanceShaders', '-framework', 'MetalPerformanceShadersGraph'])
        cache = out / 'm2v-cache'
        shutil.rmtree(cache, ignore_errors=True)
        cache.mkdir()

        def plugin_host_verdict(result):
            lines = result.stdout.splitlines()
            device = next((l for l in lines if l.startswith('device: ')), 'no device')
            verdict = next((l for l in lines if l.startswith(('PASS', 'FAILED', 'FAIL'))), 'no verdict')
            return result.returncode == 0 and verdict.startswith('PASS'), f'{device}; {verdict}'
        # -slot4: the same as a process in a small slot (HOSTSIM_SLOT=4, the hostsim's 124 MiB app window, smaller than piano's 448 MiB
        # ones): the panel-sized IOSurface churn then needs every import's GPU range back before the next one.
        # -reslot: the enumeration probe in slot 4, the device's connection in slot 5 (HOSTSIM_SLOT_REOPEN), another window: Turnip
        # 0006 takes the device's own (without it every BoMap fell outside the window, BadArgument, run attend4).
        for label, extra in [('plugin_host-16k', {}), ('plugin_host-4k', {'HOSTSIM_PAGE_SIZE': '4096'}),
                             ('plugin_host-slot4', {'HOSTSIM_PAGE_SIZE': '4096', 'HOSTSIM_SLOT': '4'}),
                             ('plugin_host-reslot', {'HOSTSIM_PAGE_SIZE': '4096', 'HOSTSIM_SLOT': '4', 'HOSTSIM_SLOT_REOPEN': '5'})]:
            check(label, [host, executable, library, cache], extra, plugin_host_verdict)
        # The kernel as piano's kext builds it: the 48-bit input and its places (2026-12-23), the per-object limit the place's.
        macos = {'DYLD_INSERT_LIBRARIES': str(macos_shim), 'HOSTSIM_PAGE_SIZE': '4096'}
        if a.bridge_regressions:
            check('plugin_host-drawable-completion', [host, executable, library, cache],
                  dict(macos, PIANO_TEST_DRAWABLE_COMPLETION='1'), plugin_host_verdict)
        for label, extra in [('plugin_host-macos', {}), ('plugin_host-macos-scatter', {'HOSTSIM_SCATTER': '1'}),
                             ('plugin_host-macos-purgeable', {'PIANO_TEST_PURGEABLE': '1', 'TU_DARWIN_BO_CACHE': '0'}),
                             ('plugin_host-macos-slot4', {'HOSTSIM_SLOT': '4'})]:
            check(label, [host, executable, library, cache], dict(macos, **extra), plugin_host_verdict)

        # 5. The plugin's abort reporter (tooling/metal/turnip-a830/abort_reporter.mm): a process with it dies as it would have (the same
        #    signal) and says why on stderr first: the reason, the crash-reporter message, the stack.
        reporter_source = D / 'tooling/metal/turnip-a830/reporter_host.mm'
        if (D / 'tooling/metal/turnip-a830/abort_reporter.mm').is_file() and reporter_source.is_file():
            reporter = out / 'reporter_host'
            if stale(reporter, reporter_source):
                run(['xcrun', 'clang++', *ARCH, '-fobjc-arc', '-std=c++17', '-O1', '-x', 'objective-c++', reporter_source, '-o', reporter,
                     '-framework', 'Foundation'])
            import signal
            for mode, number, wanted in [('abort', signal.SIGABRT, 'crash message (reporter_host): reporter check'),
                                         ('exception', signal.SIGABRT, 'an uncaught exception'),
                                         ('fault', signal.SIGSEGV, 'SIGSEGV')]:
                def reporter_verdict(result, number=number, wanted=wanted):
                    lines = result.stderr.splitlines()
                    died = result.returncode in (-number, -signal.SIGBUS) if number == signal.SIGSEGV else result.returncode == -number
                    ok = died and any('abort reporter installed' in l for l in lines) and any(wanted in l for l in lines) and \
                        any(': #0 ' in l for l in lines)
                    return ok, f'exit {result.returncode}; ' + '; '.join(l.split(': ', 2)[-1] for l in lines if wanted in l)[:150]
                check(f'abort_reporter-{mode}', [reporter, executable, mode], {'PIANO_METAL_REPORT': '2'}, reporter_verdict)
    else:
        print(f'SKIP plugin_host: no {executable}')

    for failure in failures:
        print('\n' + failure, file=sys.stderr)
    if failures:
        raise SystemExit(f'{len(failures)} check(s) failed')
    print(f'PASS: Turnip ({library.name}, arm64e) on Adreno830 ABI v6 over the host kernel stack: AGXAccelerator, versioned plugin open, '
          'NTNL tunnel; no GPU')


if __name__ == '__main__':
    main()
