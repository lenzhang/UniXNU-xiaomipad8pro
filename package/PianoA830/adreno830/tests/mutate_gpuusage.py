#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Mutation check for tests/test_gpuusage.cpp (W-097, the GPU usage Activity Monitor shows).

Each mutant is a regression the accounting or the published figures must never ship with: a reused CP timing slot read as the
job's own, a wrong tick conversion, a stale owner charged, a refresh limit that never or always refreshes, a utilization
interval that is not the reader's, a key that carries the other figure. The script copies the driver sources into a temporary
directory (TMPDIR) per mutant, applies one exact-once edit, builds and runs test_gpuusage there with the host runner (the
ADRENO830_MACOS pass, ASan/UBSan; argument: parallel builds, default 3) and fails if any mutant still passes or no longer
applies. Nothing is written into the checkout. Run it after changing the accounting, the timing slots, NativeAdrenoUsage.h or
the test.
"""
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]          # package/PianoA830/adreno830
PACKAGE = ROOT.parent                               # package/PianoA830

MUTANTS = {
    'reuse guard dropped': ('NativeAdrenoSubmit.cpp',
        'NativeAdrenoFenceDistance(job.fence,ring_->lastSubmitted())<a830cptiming::Slots-1 &&', ''),
    'reuse guard without the rollover margin': ('NativeAdrenoSubmit.cpp',
        'ring_->lastSubmitted())<a830cptiming::Slots-1 &&', 'ring_->lastSubmitted())<a830cptiming::Slots &&'),
    'reuse distance ignores the fence-0 hole': ('NativeAdrenoSubmit.cpp',
        'NativeAdrenoFenceDistance(job.fence,ring_->lastSubmitted())', '(ring_->lastSubmitted()-job.fence)'),
    'owner kept after release': ('NativeAdrenoSubmit.cpp', '    job.owner=nullptr;\n', ''),
    'owner never recorded': ('NativeAdrenoSubmit.cpp', 'job->owner=owner;', '(void)owner;'),
    'retire charges nothing': ('NativeAdrenoSubmit.cpp', '    chargeLocked(job);\n', ''),
    'untimed jobs not counted': ('NativeAdrenoSubmit.cpp', '        job.owner->noteUntimed();', '        (void)0;'),
    'span without the order check': ('A830CpTiming.h', 'if(issue>run || run>=', 'if(run>='),
    'span limit inclusive': ('A830CpTiming.h', 'run>=uint64_t(CounterHz)*LimitSeconds', 'run>uint64_t(CounterHz)*LimitSeconds'),
    'ticks as 52 ns': ('A830CpTiming.h', 'return ticks*625/12;', 'return ticks*52;'),
    'gpu time stored, not added': ('NativeAdrenoStatus.h', '__atomic_fetch_add(&gpu_ns_,ns,', '__atomic_store_n(&gpu_ns_,ns,'),
    'refresh always due': ('NativeAdrenoUsage.h', '    if(seen && now>=seen && now-seen<interval)return false;\n', ''),
    'refresh never due again': ('NativeAdrenoUsage.h', 'if(seen && now>=seen && now-seen<interval)return false;',
        'if(seen)return false;'),
    'percent truncated': ('NativeAdrenoUsage.h', 'return uint32_t((part*200/whole+1)/2);', 'return uint32_t(part*100/whole);'),
    'percent not clamped': ('NativeAdrenoUsage.h', '        if(part>=whole)return 100;\n', ''),
    'GPU time key carries the submit time': ('NativeAdrenoUsage.h', 'set(kAccumulatedGpuTime,status.gpuNs());',
        'set(kAccumulatedGpuTime,status.submitted());'),
    'utilization span 0.5 s': ('NativeAdrenoUsage.h', 'SpanNs=900*kMsNs', 'SpanNs=500*kMsNs'),
    'utilization keeps a ring the governor restarted': ('NativeAdrenoUsage.h',
        'if(count_ && (busyNs<at(0).busyNs || nowNs<at(0).nowNs)) count_=0;', ''),
    'utilization uses stale checkpoints': ('NativeAdrenoUsage.h', 'if(nowNs-c.nowNs<StaleNs)', 'if(true)'),
    'submitter class misspelt': ('NativeAdrenoUsage.h', 'kSubmitterClass="IOAccelSubmitter2"', 'kSubmitterClass="IOAccelSubmitter"'),
}


def stage(temporary):
    src = temporary / 'src'
    shutil.copytree(ROOT, src / 'adreno830', ignore=shutil.ignore_patterns('build', '*.o'))
    for name in ('include', 'PianoThermal', 'PianoDpu'):
        (temporary / name).symlink_to(PACKAGE.parent / name, target_is_directory=True)
    (src / 'board').symlink_to(PACKAGE / 'board', target_is_directory=True)
    kits = src / 'UniXNU/kits'
    kits.mkdir(parents=True)
    for name in ('ArmSmmu4K', 'AdrenoPM4'):
        (kits / name).symlink_to(PACKAGE / 'kits' / name)
    return src / 'adreno830'


def passes(copy, out):
    result = subprocess.run([sys.executable, str(copy / 'tests/run-host-tests.py'), '--unixnu', str(copy.parent / 'UniXNU'),
                             '--out', str(out), '--macos', 'test_gpuusage'], capture_output=True, text=True)
    return result.returncode == 0 and 'test_gpuusage: PASS' in result.stdout


def mutant(temporary, index, file, before, after):
    """One mutant in its own copy: None when the edit no longer applies, else whether the test still passes."""
    work = temporary / f'm{index}'
    work.mkdir()
    copy = stage(work)
    path = copy / file
    text = path.read_text()
    if text.count(before) != 1:
        return None
    path.write_text(text.replace(before, after))
    return passes(copy, work / 'out')


def main():
    jobs = int(sys.argv[1]) if len(sys.argv) > 1 else 3   # parallel builds (the host rule: at most 4)
    with tempfile.TemporaryDirectory() as temporary:
        temporary = Path(temporary)
        base = temporary / 'base'
        base.mkdir()
        if not passes(stage(base), base / 'out'):
            print('FAIL: test_gpuusage does not pass on the unmutated sources')
            return 1
        survived, stale = [], []
        with ThreadPoolExecutor(max_workers=jobs) as pool:
            futures = {pool.submit(mutant, temporary, index, *edit): name for index, (name, edit) in enumerate(MUTANTS.items())}
            for future in as_completed(futures):
                name, alive = futures[future], future.result()
                if alive is None:
                    stale.append(name)
                    print(f'STALE: {name}', flush=True)
                    continue
                print(f'{"SURVIVED" if alive else "killed"}: {name}', flush=True)
                if alive:
                    survived.append(name)
        if stale:
            print(f'FAIL: {len(stale)} mutants no longer apply: {", ".join(stale)}')
        if survived:
            print(f'FAIL: {len(survived)} mutants survived: {", ".join(survived)}')
        if stale or survived:
            return 1
        print(f'PASS: all {len(MUTANTS)} test_gpuusage mutants killed')
        return 0


if __name__ == '__main__':
    sys.exit(main())
