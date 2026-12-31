#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run the Adreno830 host tests (IMPLEMENTATION_PLAN 0.3 C1).

Every test is compiled with clang/clang++ (xcrun's on a Mac) -O2 -Wall -Wextra -Werror -fsanitize=address,undefined against host
doubles: IOKit/IOTypes.h and the other kernel headers the driver includes are replaced by tests/XnuMemoryFixture.h (and
kern/clock.h by tests/Adreno830HostClock.h). Each test must exit 0 and print its PASS line; known tests must print exactly
the pinned line. Tests not in the table (new modules) are discovered: tests/test_sm8750_<name>.c is built with the
platform/sm8750 sources whose name contains <name> (or all of them), tests/test_<name>.cpp with the repository sources
named like <name>; a test may instead list its sources in a comment line "host-test: <path> <path> ...".
Paths starting with kits/ in that line are relative to --unixnu.
With a UniXNU build tree (--tree, or found under --unixnu), every kernel object is also compiled with the tree's real
XNU compile records and the archive symbols are checked (scripts/build-adreno830.py into build/host-tests/kernel).
"""
import argparse
import json
import os
import re
import subprocess
import sys
import threading
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
XCRUN = ['xcrun'] if sys.platform == 'darwin' else []
TESTS = ROOT / 'tests'
FLAGS = ['-O2', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined']
# The tests that are also built with TSan, which ASan excludes, and run with --threads.
THREAD_FLAGS = ['-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=thread']
THREADED = {'test_places', 'test_vmlocks', 'test_a830fence', 'test_frameledger', 'test_fenceline', 'test_leaserace'}   # test_vmlocks: the VM's table and records locks; test_a830fence: the waiters against the watchdog's catch-up (W-025)
# ArmSmmu4K (the static builder) and ArmSmmu4KPaged (the on-demand tables, GPU-PAGED P0a): test_pagedvm compares them.
SMMU_HOST = ['ArmSmmu4KContext', 'ArmSmmu4KProgram', 'ArmSmmu4KLive', 'ArmSmmu4KStreams', 'ArmSmmu4K', 'ArmSmmu4KPaged']
CORE = ['NativeAdrenoMemory.cpp', 'NativeAdrenoSmmuMemory.cpp']
SUBMIT = CORE + ['NativeAdrenoVm.cpp', 'NativeAdrenoRing.cpp', 'A830Rings.cpp', 'NativeAdrenoSubmit.cpp', 'Adreno830Status.cpp',
                 'tests/A830HostSched.cpp']
# name: (repository sources, extra host objects, pinned PASS line or None, note). Every other test_*.c/.cpp is discovered
# (its "host-test:" line, else the sources named like it).
KNOWN = {
    'test_memory': (['NativeAdrenoMemory.cpp'], [],
        'PASS: 18 allocation profiles, 16 allocation/cache/lifetime failure controls, 20 argument/CPU refusal controls', ''),
    'test_smmu_memory': (CORE, ['smmu'], 'PASS: 34 native allocator/table-pool bindings and 4 capacity/scatter/publication/'
        'ownership refusals; no hardware context enabled', ''),
    'test_vm_alias': ([], [], 'PASS: physical alias index 2048 oracle profiles / 524288 queries; 65536 reversed spans and '
        'exact gap boundaries', ''),
    'test_vm': (CORE + ['NativeAdrenoVm.cpp'], ['smmu'],
        'PASS: VM over the A830 programmer: attach proves regions and routes once, 200 map/unmap rounds under pending faults '
        'never poison, per-buffer fence unmap, 64-bit TLBIVAL, 4 GiB (2053), 2 GiB (1027) and 16 GiB (8209, BOs across and past 4 GiB) apertures with reserved windows, '
        '13 coherence-policy checks, coherent table walk, 3 poisoning paths, kit-stream attach, 600 locked concurrent '
        'transactions', 'M2/M7/M10'),
    'test_ring': (['NativeAdrenoRing.cpp'], ['pm4'],
        'PASS: Gen8 ring: register-free attach, kernel/raw/framed packets with both SRAM inits, fenced WPTR 10 us x 200 with '
        'poison on failure, Busy vs NoResources, exact publication, A830Fence waiter, ring lock, recovery (16 cases)', 'M4/M10'),
    'test_userclient': (SUBMIT + ['NativeAdrenoUserClient.cpp', 'NativeAdrenoTimer.cpp'], ['smmu', 'pm4', 'proc'],
        'PASS: 24 user-client blocks over software SMMU/CP peers: transaction with wait_fence validated against the ring (no '
        'CPU wait), per-connection faults with FAR attribution, 32 slots with 4 GiB (1+3 large+8 small)/16 GiB (1+3 large+28 '
        'small)/2 GiB windows, slot classes (apps leave 3/4 small slots to the listed processes, which may borrow a large one; an '
        'app never takes a large one), per-name rows (an idle row without '
        'hangs given up), the grant and large-client lists and the open policy and the hang limit, capacity 256..16384, '
        'imports with direction-split maintenance, M9 scanout '
        'import, FIFO handle quarantine (4096) and slot encoding, ring-full retry vs Busy, M10 lock use (no Memory lock on owned BO allocation or release), dispatch sizes, refusals, teardown, device info, two clients, late scope, retire, contiguous '
        'fallback, lost doorbell, CPU leases, queues, connection bytes by kind, teardown past a refused object, the external '
        'range\'s second in-flight job (machdep.piano_gpu_ext_inflight=2) with the third waiting and an in-order retire', 'M7/M9/M10'),
    'test_pagedvm': ([], ['smmu'],
        'PASS: paged native4K kit: 5 PTE profiles byte-equal to ArmSmmu4KBuild at 32/36/39 bits and accepted by the live audit '
        '(34908 leaves, 7 classes); 16 reserve/commit failure cases; 9 shared-root checks; 11 TLB plan checks; 12 hint checks; '
        '28 block/split checks; 8 audit findings; 2 churn runs (8000 operations, every table page back); gpu-daily3 peak replay '
        '5328 objects 3068 MiB: '
        '1565 table pages '
        'global, 1582 per process (18 spaces), worst case 32834', 'GPU-PAGED P0a'),
    # UniXNU-piano (2026-11-23, GPU-PAGED P1): the GPU VM's paged mode (piano-gpu-mem=paged) and the gpu-paged0c peak replay at 1/16
    'test_p1vm': (SUBMIT + ['NativeAdrenoSmmuContext.cpp', 'NativeAdrenoUserClient.cpp', 'NativeAdrenoTimer.cpp'], ['smmu', 'pm4', 'proc'], None, 'GPU-PAGED P1'),
    # UniXNU-piano (2026-12-23, W-091): the connections' places over their life; its threads also with TSan (THREADED).
    'test_places': (SUBMIT + ['NativeAdrenoSmmuContext.cpp', 'NativeAdrenoUserClient.cpp', 'NativeAdrenoTimer.cpp'], ['smmu', 'pm4', 'proc'], None, 'W-091'),
    # UniXNU-piano (2026-11-23, GPU-PAGED P1b): split user BOs wired in parallel, and the allocation path's micro-benchmark
    'test_p1wire': (['NativeAdrenoMemory.cpp'], [], None, 'GPU-PAGED P1b'),
    # UniXNU-piano (2026-12-08, unified memory WP5): the reclaim order the publish shell applies (NativeAdrenoReclaim.h); its
    # steps are the kernel's arbitration classes (k27 0136, the pressure pass's class handlers); a handler returns what its step
    # released (k27 0139)
    'test_reclaim': (['NativeAdrenoReclaim.h'], [],
        'PASS: reclaim order (unified memory WP5): 31 checks: quiet before 10 s / 1 s / 0 s by level and 0 on a shortage; Volatile BOs '
        'first from the warning level or a shortage; the quietest connection first, equal activities stable, the render server after every '
        'other connection; the class steps (cache, background, render server) are the whole pass; 20000 random orders equal a stable sort '
        'and the two class calls park the whole pass\'s connections in its order; what a step released is the bytes purged plus the bytes '
        'parked, never below 0', 'unified memory WP5'),
    # UniXNU-piano (2026-12-08, memory policy A1 on claude/next): every client BO charged to its client's task (setOwnership at
    # BoAlloc; this line's BO entries are purgeable, so the call charges), kernel objects never; park/volatile/purge keep the owner
    'test_ownership': (SUBMIT + ['NativeAdrenoUserClient.cpp', 'NativeAdrenoTimer.cpp'], ['smmu', 'pm4', 'proc'],
        'PASS: memory policy A1 (claude/next): 211 checks: setOwnership once per client BO entry (its parts too) with the client\'s '
        'task, the graphics tag and the kernel flag, CHARGING on purgeable entries and never for a kernel object; park, volatile, purge '
        'and resume keep the owner and the charge; a refused call (entry not purgeable) counted with its status, the BO unchanged, no '
        'reference kept; the reference goes back with the BO; the connection\'s own task through the user client, two connections, the '
        'physical-mask path, the paged row, the chunk bound falling back to the page list the client still charges', 'memory policy A1'),
    'test_timer': (['NativeAdrenoTimer.cpp'], [],
        'PASS: GMU AO counter at gmu +0x47100/+0x47104 and CP 0x8E7/0x8E8, 19 high-low-high reads (rollovers included), 12 '
        'refusals over a software counter peer', 'M6'),
    'test_client': (SUBMIT + ['NativeAdrenoUserClient.cpp', 'NativeAdrenoTimer.cpp', 'NativeAdrenoClient.cpp'],
                    ['smmu', 'pm4', 'proc'],
        'PASS: 1 userspace-to-kernel round trip including CPU mapping leases, queue lifecycle and a wait_fence validated '
        'without CPU wait, 1 version mismatch, 1 altered-size rejection and 8 client-side refusals over software SMMU/CP '
        'peers', 'M7'),
    'test_board': (['NativeAdrenoBoard.cpp'], [],
        'PASS: 4 real SM8750/PKX110 cell sets (GPU 4+3 windows, GMU 2 windows, #iommu-cells=2 SIDs 0/1/2/5) and 19 '
        'malformed/limit refusals over the device-tree parser', '13T device tree'),
    # UniXNU-piano (2026-12-24): the one shared Sm8750Scm (package/PianoPower), its test moved to PianoPower/tests.
    'test_sm8750_scm': (['../../PianoPower/Sm8750Scm.c'], [], None, 'shared SCM layer'),
    'test_sha256': (['NativeAdrenoSha256.cpp', 'NativeAdrenoFirmware.cpp'], [], None, 'run per gen80000 image'),
    'test_gmumem': (CORE + ['NativeAdrenoVm.cpp', 'NativeAdrenoGmuMemory.cpp'], ['smmu', 'pm4'],
        'PASS: 5 PREALLOC plans (PKX110: 4 CACHE regions 0x76000 bytes, persist/log/HFI at 0x60000000/4000/8000), 24 '
        'refusals, 4 allocations with write-combined regions and a scattered fallback over host doubles', 'M3'),
    'test_gmumap': (CORE + ['NativeAdrenoVm.cpp', 'NativeAdrenoGmuMemory.cpp'], ['smmu', 'pm4'],
        'PASS: 7 PREALLOC GMU regions mapped at their GMU addresses (CACHE privileged RWX, persist/log/HFI privileged RW), 1 '
        'rolled-back failed map, 5 refusals, unmap and release over a software SMMU peer', 'M3'),
    'test_smmuctx': (CORE + ['NativeAdrenoSmmuContext.cpp'], ['smmu'],
        'PASS: 4 SMMU context cases with an injected programmer: kit image from the SMMU\'s IDs, claim before program, route '
        'after, LPAC on the enabled bank, TTBR1 guard as ASID|table, fault before disable, 5 poisoning failures', 'M2'),
    # test_gmuctx includes ../A830Smmu.cpp itself: A830Smmu.cpp must not be listed here.
    'test_gmuctx': (CORE + ['NativeAdrenoVm.cpp', 'NativeAdrenoGmuMemory.cpp', 'NativeAdrenoSmmuContext.cpp',
                    'NativeAdrenoGmuContext.cpp'], ['smmu', 'mmio'],
        'PASS: 5 GMU context cases with the A830Smmu programmer (CB2, slot 1, SID 5, ASID 3) over the hypervisor-emulated '
        'SMMU model: complete bring-up with the GMU memory mapped, moved slot, dropped TCR write, map-hook failure, refusals',
        'M2/M3'),
    'test_pwrup': (['NativeAdrenoPwrup.cpp'], [],
        'PASS: 1 exact cpu_gpu_lock image, 1 Gen8 list (77 IFPC + 49 pwrup pairs, 60 pipe triplets) with zero tail, 1 empty '
        'list, 1 PIPE_NONE triplet, 6 capacity/argument refusals and 2 aperture refusals', 'M4'),
    'test_status': (['Adreno830Status.cpp'], [],
        'PASS: 29 exact row layouts, 20384 bounded rows (worst cases on every page and random blocks, 80524 rows checked), '
        '11 publish transitions and 10 run-time writers; seq, the overlay and the registry move only on changed text', 'M0'),
    'test_start': (['Adreno830Status.cpp', 'Adreno830Start.cpp', 'NativeAdrenoFirmware.cpp', 'NativeAdrenoSha256.cpp', 'A830Perfctr.cpp'], ['pm4'],
        'PASS: 17 full runs, 12 pagani-gpu-stop runs, 56 injected stage failures (each failing once with the module\'s step '
        'and reason, S5 cold boot at most 3 attempts), 110 S0 board faults, 12 power/recovery hooks and 23 boot-argument '
        'cases over host doubles', 'M0'),
    'test_sm8750_power': (['platform/sm8750/Sm8750GpuPower.c'], [],
        'PASS: SM8750 GPU power-up follows the Linux clock semantics observed on PKX110', ''),
    # test_a830trace builds tests/test_start.cpp (main renamed) for its doubles: the same sources and kit object.
    'test_a830trace': (['Adreno830Status.cpp', 'Adreno830Start.cpp', 'NativeAdrenoFirmware.cpp', 'NativeAdrenoSha256.cpp', 'A830Perfctr.cpp'], ['pm4'],
        'PASS: A830Trace 13 line-level cases; S1-S3 over scripted register traffic, design and annibale profiles: 2 verbatim '
        'runs (every access in order with stage, step, block, address and value, writes before they land, SMCs before the '
        'instruction; design 1113 lines), 2 counted runs (polls 1-4 and powers of two, sequential runs to 16, 9 end lines; '
        'design 463 lines), 8 silent runs (pagani-gpu-trace=0 or the log off), 2 stage failure and S0 refusal (trace=3) '
        'cases, 1 quiet CX seed, 3 operation scopes, 6 aperture notes (16, 4 and 2 GiB)', 'pagani-gpu-trace'),
}
# Tests expected to fail until their milestone rewrites them; an unexpected pass is reported so the entry can go. Empty
# since the integration of M1-M13: test_vm, test_gmumap, test_submit, test_userclient and test_client pass.
EXPECTED_FAIL = {}
# Tests of code the architecture retired. Their files are gone (test_gmuconfig, test_gmuplatform, test_gpu, test_irq,
# test_cpinit were deleted with the code); a test listed here would be reported as SKIP.
RETIRED = {}
# Register tests whose one input-dependent comparison is expected to skip until its input is published: the test still
# runs with --skip-mesa (its input-independent layout and value checks) and only check_against_mesa() is reported as SKIP.
# test_a830regs compares A830Regs.h with upstream's docs/inputs/regs Mesa export, which the published Adreno830 does not
# carry; a local docs/inputs/regs with both exports runs the comparison too.
EXPECTED_SKIP = {
    'test_a830regs': 'needs upstream docs/inputs/regs (not published)',
}
EXPECTED_SKIP_FILES = ('a8xx_regs.txt', 'a8xx_gmu_regs.txt')


def run(command, **kw):
    return subprocess.run([str(c) for c in command], capture_output=True, text=True, **kw)


class Runner:
    def __init__(self, args):
        self.out = args.out
        self.flags = [flag for flag in FLAGS if not args.plain or not flag.startswith('-fsanitize=')]
        self.out.mkdir(parents=True, exist_ok=True)
        self.kits = args.unixnu / 'kits'
        self.failures, self.passed, self.skipped, self.expected_failures = [], 0, [], []
        includes = self.out / 'host-include'
        for name in ('IOKit/IOTypes.h', 'IOKit/IOReturn.h', 'IOKit/IOBufferMemoryDescriptor.h', 'IOKit/IOLib.h', 'kern/task.h'):
            path = includes / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text('#include "XnuMemoryFixture.h"\n')
        (includes / 'kern/clock.h').write_text('#include "Adreno830HostClock.h"\n')
        # NativeAdrenoCpu.cpp's kernel headers (the preemption pin, the page sizes, the page cache attributes): the CPU doubles.
        for name in ('kern/cpu_data.h', 'vm/vm_map.h', 'mach/vm_param.h', 'vm/memory_types.h'):
            path = includes / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text('#include "Adreno830HostCpu.h"\n')
        self.includes = ['-I', includes, '-I', TESTS, '-I', ROOT, '-I', ROOT.parents[1] / 'include',
                         '-I', ROOT.parents[1] / 'PianoPower'] + (['-DADRENO830_MACOS'] if args.macos else [])
        self.objects, self.sources, self.turns, self.lock = {}, {}, {}, threading.Lock()
        self.local = threading.local()

    def say(self, line):
        """One line of the running test; the lines of a test stay together and the tests in their order."""
        self.local.lines.append(line)

    def host_objects(self, kinds, flags, tag=''):
        with self.lock:   # the tests share them
            return self.shared_objects(kinds, flags, tag)

    def shared_objects(self, kinds, flags, tag):
        result = []
        suffix = f'-host{tag}.o'
        for kind in kinds:
            key = (kind, tuple(flags))
            if key not in self.objects:
                if kind == 'proc':   # kernel process query the user client records with each import
                    source = self.out / 'proc-host.c'
                    source.write_text('int proc_selfpid(void);\nint proc_selfpid(void) {return 100;}\n')
                    obj = self.out / f'proc{suffix}'
                    result_ = run([*XCRUN, 'clang', '-std=c11', *flags, '-c', source, '-o', obj])
                    if result_.returncode:
                        raise SystemExit(f'host double proc_selfpid: {result_.stderr[-2000:]}')
                    self.objects[key] = [obj]
                    result += self.objects[key]
                    continue
                stems = {'smmu': SMMU_HOST, 'mmio': ['ArmSmmu4KMmio'], 'pm4': ['AdrenoPM4']}[kind]
                kit = self.kits / ('AdrenoPM4' if kind == 'pm4' else 'ArmSmmu4K')
                built = []
                for stem in stems:
                    obj = self.out / f'{stem}{suffix}'
                    result_ = run([*XCRUN, 'clang', '-std=c11', *flags, '-c', kit / f'{stem}.c', '-o', obj])
                    if result_.returncode:
                        raise SystemExit(f'host kit {stem}: {result_.stderr[-2000:]}')
                    built.append(obj)
                self.objects[key] = built
            result += self.objects[key]
        return result

    def source_object(self, source, std, flags, tag, includes):
        """(object, '') of one source of the driver, compiled once for all the tests that link it, or (None, the compiler's words)."""
        source = source.resolve()
        key = (source, std, tuple(flags))
        with self.lock:
            turn = self.turns.setdefault(key, threading.Lock())
        with turn:
            if key not in self.sources:
                obj = self.out / f"{'-'.join(source.parts[-3:])}{std}{tag}.o"
                define = ['-DADRENO830_HOST_TEST'] if source.suffix == '.cpp' else []
                result = run([*XCRUN, 'clang++' if define else 'clang', std, *flags, *define, *includes, '-c', source, '-o', obj])
                self.sources[key] = (None, result.stdout + result.stderr) if result.returncode else (obj, '')
        return self.sources[key]

    def build(self, name, test, sources, kinds, flags=None, tag=''):
        binary = self.out / (name + tag)
        flags = flags or self.flags
        c_sources = [s for s in sources if s.suffix == '.c']
        cpp_sources = [s for s in sources if s.suffix == '.cpp']
        objects = self.host_objects(kinds, flags, tag)
        includes = self.includes + ['-I', self.kits / 'ArmSmmu4K', '-I', self.kits / 'AdrenoPM4',
                                    '-I', self.kits / 'AdrenoFirmware', '-I', ROOT / 'platform/sm8750']
        if sys.platform != 'darwin' and cpp_sources:   # a Mac links libSystem's
            cpp_sources.append(TESTS / 'mach_absolute_time.cpp')
        if test.suffix == '.c' and not cpp_sources:
            command = [*XCRUN, 'clang', '-std=c11', *flags, '-I', ROOT / 'platform/sm8750', '-I', TESTS,
                       '-I', ROOT.parents[1] / 'PianoPower', test, *c_sources, '-o', binary]
        else:
            std = '-std=c++17' if name == 'test_vm_alias' else '-std=c++23'
            compiled = []
            for source in [*cpp_sources, *c_sources]:
                obj, error = self.source_object(source, std if source.suffix == '.cpp' else '-std=c11', flags, tag, includes)
                if error:
                    return None, error
                compiled.append(obj)
            cpp = compiled[:len(cpp_sources)]
            command = [*XCRUN, 'clang++', std, *flags, '-DADRENO830_HOST_TEST', *includes, *cpp, test, *objects,
                       *compiled[len(cpp):], '-o', binary]
        result = run(command)
        if result.returncode:
            return None, result.stdout + result.stderr
        return binary, ''

    def check(self, name, binary, expected, arguments=(), label=None):
        label = label or name
        result = run([binary, *arguments], timeout=600)
        lines = [line for line in result.stdout.splitlines() if line.startswith('PASS')]
        if name in EXPECTED_FAIL:
            if result.returncode or not lines:
                detail = (result.stdout + result.stderr).strip().splitlines()
                self.say(f'XFAIL {label}: {EXPECTED_FAIL[name]} ({detail[-1] if detail else "no output"})')
                self.expected_failures.append(name)
            else:
                self.failures.append(f'{label}: passed but is listed in EXPECTED_FAIL; remove the entry')
                self.say(f'XPASS {label}: {lines[-1]}')
            return
        if result.returncode or not lines:
            self.failures.append(f'{label}: exit {result.returncode}\n{(result.stdout + result.stderr)[-3000:]}')
            self.say(f'FAIL {label}')
            return
        if expected and lines[-1] != expected:
            self.failures.append(f'{label}: printed\n  {lines[-1]}\nexpected\n  {expected}')
            self.say(f'FAIL {label}: unexpected PASS line')
            return
        with self.lock:
            self.passed += 1
        self.say(f'{label}: {lines[-1]}')


def discovered_sources(test, unixnu):
    text = test.read_text(errors='replace')
    directive = re.search(r'host-test:\s*([^\n*]+)', text)
    if directive:
        return [(unixnu if item.startswith('kits/') else ROOT) / item for item in directive.group(1).split()]
    name = test.stem.removeprefix('test_')
    if name.startswith('sm8750_'):
        token = name.removeprefix('sm8750_').replace('_', '')
        platform = sorted((ROOT / 'platform/sm8750').glob('*.c'))
        matched = [p for p in platform if token in p.stem.lower()]
        return matched or platform
    token = name.replace('_', '')
    return [p for p in sorted(ROOT.glob('*.cpp')) if p.stem.lower().removeprefix('nativeadreno') == token
            or p.stem.lower() == token or p.stem.lower().removeprefix('adreno830') == token]


def find_tree(unixnu):
    for out in ('out-gpu', 'out'):
        for tree in sorted((unixnu / out).glob('*/*/*/tree')):
            if (tree / 'drivers/Adreno830').exists() and (tree / RECORD).is_file():
                return tree
    return None


RECORD = Path('build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json')


def suite(runner, args, test):
    name = test.stem
    if name in args.skip:
        runner.say(f'SKIP {name}: requested by --skip')
        runner.skipped.append(name)
        return
    if name in RETIRED:
        runner.say(f'SKIP {name}: {RETIRED[name]}')
        runner.skipped.append(name)
        return
    skip_arguments = []
    if name in EXPECTED_SKIP and not all((ROOT / 'docs/inputs/regs' / file).is_file() for file in EXPECTED_SKIP_FILES):
        skip_arguments = ['--skip-mesa']
    if name == 'adreno_display_lease_host':
        sources, kinds, expected, note = [], [], None, ''
    elif name in KNOWN:
        sources, kinds, expected, note = KNOWN[name]
        sources = [ROOT / s for s in sources]
    else:
        sources, kinds, expected, note = discovered_sources(test, args.unixnu), ['smmu', 'pm4'] if test.suffix == '.cpp' else [], None, 'discovered'
    binary, error = runner.build(name, test, sources, kinds)
    if not binary:
        runner.failures.append(f'{name}: build failed\n{error[-3000:]}')
        runner.say(f'FAIL {name}: build')
        return
    if note and note != 'M0':
        runner.say(f'  ({name}: {note})')
    if name != 'test_sha256':
        runner.check(name, binary, expected, skip_arguments)
        if name in THREADED:
            binary, error = runner.build(name, test, sources, kinds, THREAD_FLAGS, '-tsan')
            if binary:
                runner.check(name, binary, None, ['--threads'], label=f'{name} (TSan)')
            else:
                runner.failures.append(f'{name} (TSan): build failed\n{error[-3000:]}')
                runner.say(f'FAIL {name}: TSan build')
        if skip_arguments:
            runner.say(f'SKIP {name} comparison: {EXPECTED_SKIP[name]}')
            runner.skipped.append(f'{name} comparison')
        if name == 'test_userclient':
            runner.check(name, binary, None, ['--abi-extensions'], label='test_userclient (ABI extensions)')
            runner.check(name, binary, None, ['--surface-fence'], label='test_userclient (surface fence)')
        if name == 'test_p1vm':
            runner.check(name, binary, None, ['--pin-table'], label='test_p1vm (pin table)')
        return
    runner.check(name, binary, 'PASS: 4 FIPS vectors; no firmware path supplied', label='test_sha256 (vectors)')
    if not args.firmware:
        runner.say('SKIP test_sha256 gen80000 images: no --firmware')
        runner.skipped.append('test_sha256 firmware')
        return
    pins_path = args.pins or args.firmware.resolve().parents[2] / 'scripts/data/sm8750-gpu-inputs.json'
    pins = json.loads(pins_path.read_text())['firmware']['files']
    for file, pin in pins.items():
        path = args.firmware / file
        if not path.is_file():
            runner.failures.append(f'test_sha256: {path} missing')
            continue
        runner.check(name, binary,
                     f'PASS: 4 FIPS vectors and the pinned GMU firmware ({pin["bytes"]} bytes) validated, 6 malformed/limit refusals',
                     [path, pin['sha256']], label=f'test_sha256 {file}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--unixnu', type=Path, default=ROOT.parent / 'UniXNU', help='UniXNU checkout (kits, build trees)')
    parser.add_argument('--firmware', type=Path, help='directory with the gen80000 images (test_sha256 per image)')
    parser.add_argument('--pins', type=Path, help='firmware pins (default: <firmware>/../../../scripts/data/sm8750-gpu-inputs.json)')
    parser.add_argument('--tree', type=Path, help='UniXNU build tree for the kernel-object check (default: found under --unixnu)')
    parser.add_argument('--macos', action='store_true', help='exercise the native macOS conditional paths')
    parser.add_argument('--plain', action='store_true', help='build without ASan or UBSan')
    parser.add_argument('--out', type=Path, default=ROOT / 'build/host-tests')
    parser.add_argument('--skip', action='append', default=[], metavar='NAME', help='skip an individual test (repeatable)')
    parser.add_argument('names', nargs='*', help='run only these tests (e.g. test_status)')
    args = parser.parse_args()
    tests = sorted([*TESTS.glob('test_*.c*'), TESTS / 'adreno_display_lease_host.cpp',
                    ROOT.parents[1] / 'PianoPower/tests/test_sm8750_scm.c'])
    unknown_skips = sorted(set(args.skip) - {test.stem for test in tests})
    if unknown_skips:
        parser.error('unknown tests to skip: ' + ', '.join(unknown_skips))
    runner = Runner(args)
    def one(test):
        runner.local.lines = []
        suite(runner, args, test)
        return runner.local.lines

    with ThreadPoolExecutor(int(os.environ.get('JOBS', 4))) as pool:
        for lines in pool.map(one, [t for t in tests if not args.names or t.stem in args.names]):
            if lines:
                print('\n'.join(lines), flush=True)
    if not args.names:
        tree = args.tree or find_tree(args.unixnu)
        if tree is None:
            print('SKIP kernel objects: no UniXNU build tree with drivers/Adreno830 (pass --tree)')
            runner.skipped.append('kernel objects')
        else:
            result = run([sys.executable, ROOT / 'scripts/build-adreno830.py', '--tree', tree, '--source', ROOT,
                          '--out', args.out / 'kernel'])
            output = (result.stdout + result.stderr).strip()
            if result.returncode:
                runner.failures.append(f'kernel objects ({tree}):\n{output[-3000:]}')
                print('FAIL kernel objects')
            else:
                runner.passed += 1
                print('kernel objects: ' + output.splitlines()[-1])
    for failure in runner.failures:
        print('\n' + failure, file=sys.stderr)
    print(f'\n{runner.passed} passed, {len(runner.failures)} failed, {len(runner.expected_failures)} expected failures, '
          f'{len(runner.skipped)} skipped')
    sys.exit(1 if runner.failures else 0)


if __name__ == '__main__':
    main()
