#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Mutation check for the frame ledger (NativeAdrenoFrameLedger.h, machdep.piano_gpu_frames): one mutant per rule.

Each mutant is a count that must never ship wrong: a rule of what a picture is, whose row counts it, when a row or a line may be used
again, which GPU time is nobody's, a copy taken inside a move. The script copies the driver sources into a temporary directory
(TMPDIR) per mutant, applies one exact-once edit, builds and runs the named test there with the host runner (the ADRENO830_MACOS
pass, sanitizers; argument: parallel builds, default 3) and fails if any mutant still passes or no longer applies. Nothing is written
into the checkout.
"""
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]          # package/PianoA830/adreno830
PACKAGE = ROOT.parent                               # package/PianoA830

LEDGER, SYNC, FENCE = 'test_frameledger', 'test_surfacesync', 'test_a830fence'
HEADER = 'NativeAdrenoFrameLedger.h'
MUTANTS = {
    # what is a picture
    'a read does not end the picture': (LEDGER, HEADER, 'if((old&Read) || later(between,uint32_t(old))) {', 'if(later(between,uint32_t(old))) {'),
    'another writer does not begin one': (LEDGER, HEADER, 'begins=whoOf(old)!=who || ', 'begins='),
    'another writer takes the usual path': (LEDGER, HEADER, 'if(__builtin_expect(whoOf(old)!=who || !(old&Written)', 'if(__builtin_expect(!(old&Written)'),
    'a surface without a line takes the usual path': (LEDGER, HEADER, ' || !(old&Listed),0)', ',0)'),
    'another surface in between does not begin one': (LEDGER, HEADER, 'if((old&Read) || later(between,uint32_t(old))) {', 'if(old&Read) {'),
    'nor on a surface without a line': (LEDGER, HEADER, ' || later(between,uint32_t(old));', ';'),
    'every write begins one': (LEDGER, HEADER, 'if((old&Read) || later(between,uint32_t(old))) {', 'if(true) {'),
    'every write begins one without a line': (LEDGER, HEADER, ' || later(between,uint32_t(old));', ' || true;'),
    'two surfaces of one job are two in between': (LEDGER, HEADER, 'if(between==fence)between=uint32_t(writes);\n        else ', ''),
    'the older fence wins': (LEDGER, HEADER, 'if(__builtin_expect(later(uint32_t(old),fence),0) && (old&Written))newest=uint32_t(old);', ''),
    'an unread surface counts pictures': (LEDGER, HEADER, 'while(!(old&Shared))\n', 'while(!(old&(Shared|Written)))\n'),
    'private writes not counted': (LEDGER, HEADER, 'add(row.counts[NativeAdrenoFramePrivateWrites]);', ''),
    'the first picture found is not counted': (LEDGER, HEADER, 'old&Shared?0:uint64_t(One);', '0;'),
    # read, replaced, freed
    'replaced never counted': (LEDGER, HEADER, 'if(!(old&Read))__atomic_fetch_add(&line.replaced', 'if(0)__atomic_fetch_add(&line.replaced'),
    'a read picture counts as replaced on the usual path': (LEDGER, HEADER, 'if(!(old&Read))__atomic_fetch_add(&line.replaced', '__atomic_fetch_add(&line.replaced'),
    'a read picture counts as replaced': (LEDGER, HEADER, 'const bool lost=begins && (old&(Written|Read))==Written;', 'const bool lost=begins;'),
    'replaced by another process not counted': (LEDGER, HEADER, 'if(lost)add(line->replaced);', ''),
    'a late cover erases a newer picture': (LEDGER, HEADER, 'if(!(old&Written) || !later(fence,uint32_t(old)))return;', 'if(!(old&Written))return;'),
    'covered by the render server not counted': (LEDGER, HEADER, 'if((old&(Written|Shared|Read))!=(Written|Shared))return;\n', 'return;\n'),
    'the render server\'s drawing keeps the writer': (LEDGER, HEADER, '(old&Kept)|fence,true', '(old&~uint64_t(UINT32_MAX))|fence,true'),
    'a read before the write counts': (LEDGER, HEADER, '            if(!later(fence,uint32_t(old))) {add(totals_[NativeAdrenoFrameLateReads]);return;}\n', ''),
    'a second read before the write counts': (LEDGER, HEADER, '(old&Listed) && later(fence,uint32_t(old)))', '(old&Listed))'),
    'read again counts as read': (LEDGER, HEADER, '->seen,UINT64_C(1),', '->seen,uint64_t(One),'),
    'freed not counted': (LEDGER, HEADER, 'if((old&(Written|Shared|Read))==(Written|Shared))unlined(', 'if(0)unlined('),
    # lines and rows
    'a freed surface keeps its counts': (LEDGER, HEADER, 'if(Line *line=surface.line)fold(*line,0,0);', 'if(Line *line=surface.line)line->serial=0;'),
    'a freed surface keeps its line': (LEDGER, HEADER, 'fold(*line,0,0);', 'fold(*line,0,lineSerial());'),
    'a new writer takes the counts over': (LEDGER, HEADER, '{fold(line,who,lineSerial());}', '{line.owner=who;line.serial=lineSerial();}'),
    'a line that starts again keeps its number': (LEDGER, HEADER, '{fold(line,who,lineSerial());}', '{fold(line,who,line.serial);}'),
    'a new writer is not the line\'s': (LEDGER, HEADER, 'if(get(line->owner)!=who)setOwner(*line,who);', ''),
    'a full surface table loses the counts': (LEDGER, HEADER, 'if(!line) {if(lost)unlined(whoOf(old),0,0,1);unlined(who,made,0,0);return;}', 'if(!line)return;'),
    'a row used again before its last job': (LEDGER, HEADER, 'if(!row.settled && !later(row.closed,seen))', 'if(!row.settled)'),
    'the newest closed row goes first': (LEDGER, HEADER, 'row.order<rows_[oldest].order', 'row.order>rows_[oldest].order'),
    'a pid used again keeps its row': (LEDGER, HEADER, '            if(row.connections) {\n', '            if(row.connections || row.pid==pid) {\n'),
    'the last process\' counts are lost': (LEDGER, HEADER, 'add(rows_[NativeAdrenoFrameGone].counts[i],', '(void)('),
    'the last process\' lines go to the new one': (LEDGER, HEADER, ' && rows_[at].serial()==who>>8?at', '?at'),
    'a generation aliases after 16 bits': (LEDGER, HEADER, 'rows_[at].serial()==who>>8', 'uint16_t(rows_[at].serial())==uint16_t(who>>8)'),
    'a row busy with a count sends a new process to other': (LEDGER, HEADER, '            foldEnd();   /* a surface', '            foldEnd();add(totals_[NativeAdrenoFrameRowsFull]);return NativeAdrenoFrameOther;   /* a surface'),
    'a row is given away during a count': (LEDGER, HEADER, 'if(__atomic_compare_exchange_n(&rows_[at].identity,&idle,uint64_t(serials_+1),false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED))break;', '__atomic_store_n(&rows_[at].identity,uint64_t(serials_+1),__ATOMIC_RELEASE);if(idle+1)break;'),
    'an old connection closes the new process\' row': (LEDGER, HEADER, ' || rowOf(who)!=at)return;', ')return;'),
    # the copy
    'the copy ignores moves': (LEDGER, HEADER, 'if(__atomic_load_n(&folds_begun_,__ATOMIC_RELAXED)==ended)return true;', 'return true;'),
    'a plain counter': (LEDGER, HEADER, '{if(by)__atomic_fetch_add(&to,by,__ATOMIC_RELAXED);}', '{to+=by;}'),
    # GPU time
    'mixed time goes to the last process': (LEDGER, HEADER, 'mixed_=mixed_ || (row_!=NativeAdrenoFrameRows && row_!=row);', ''),
    'time of a job without its row': (FENCE, 'A830Fence.cpp', '(row&0xffffff)==(seq&0xffffff)?row>>24', 'true?row>>24'),
    'the driver\'s jobs are a process\'': (FENCE, 'A830Fence.cpp', '    if(source==NativeAdrenoRingSourceKernel)return NativeAdrenoFrameDriver;\n', ''),
    'lost completions not counted': (FENCE, 'A830Fence.cpp', '    frames.lost(missed);\n', ''),
    'a recovery\'s fences not counted': (FENCE, 'A830Fence.cpp',
        'native_adreno_frame_ledger.total(NativeAdrenoFrameSkippedJobs,NativeAdrenoFenceDistance(seen,skip));', ''),
    # the way through a Submit
    'an app that holds a surface reads it': (SYNC, 'NativeAdrenoUserClient.h', '(source&NativeAdrenoRingSourceMask)==NativeAdrenoRingSourceRender?source:0;', 'source;'),
    'a job without a complete manifest is counted': (SYNC, 'NativeAdrenoUserClient.cpp', 'const uint32_t reader=complete?reader_:0;', 'const uint32_t reader=reader_;'),
    'jobs without a manifest not counted': (SYNC, 'NativeAdrenoUserClient.cpp', 'if(!complete && pinned)native_adreno_frame_ledger', 'if(0)native_adreno_frame_ledger'),
    "the render server's drawing is a picture": (SYNC, 'NativeAdrenoSurfaceSync.cpp', '    if((source&NativeAdrenoRingSourceMask)==NativeAdrenoRingSourceRender)native', '    if(0)native'),
    'the record\'s end is not noted': (SYNC, 'NativeAdrenoSurfaceSync.cpp', '        native_adreno_frame_ledger.freed(record->frames);\n', ''),
    'the row does not reach the stamp': (SYNC, 'NativeAdrenoRing.cpp', 'source&(NativeAdrenoRingSourceMask|NativeAdrenoRingRowMask)', 'source&NativeAdrenoRingSourceMask'),
}


def stage(temporary):
    src = temporary / 'src'
    shutil.copytree(ROOT, src / 'adreno830', ignore=shutil.ignore_patterns('build', '*.o'))
    for name in ('include', 'PianoThermal', 'PianoDpu', 'PianoPower'):
        (temporary / name).symlink_to(PACKAGE.parent / name, target_is_directory=True)
    (src / 'board').symlink_to(PACKAGE / 'board', target_is_directory=True)
    kits = src / 'UniXNU/kits'
    kits.mkdir(parents=True)
    for name in ('ArmSmmu4K', 'AdrenoPM4'):
        (kits / name).symlink_to(PACKAGE / 'kits' / name)
    return src / 'adreno830'


def passes(copy, out, test):
    result = subprocess.run([sys.executable, str(copy / 'tests/run-host-tests.py'), '--unixnu', str(copy.parent / 'UniXNU'),
                             '--out', str(out), '--macos', test], capture_output=True, text=True)
    return result.returncode == 0


def mutant(temporary, index, test, file, before, after):
    """One mutant in its own copy: None when the edit no longer applies, else whether the test still passes."""
    work = temporary / f'm{index}'
    work.mkdir()
    copy = stage(work)
    path = copy / file
    text = path.read_text()
    if text.count(before) != 1:
        return None
    path.write_text(text.replace(before, after))
    return passes(copy, work / 'out', test)


def main():
    jobs = int(sys.argv[1]) if len(sys.argv) > 1 else 3   # parallel builds (the host rule: at most 4)
    with tempfile.TemporaryDirectory() as temporary:
        temporary = Path(temporary)
        base = temporary / 'base'
        base.mkdir()
        copy = stage(base)
        for test in (LEDGER, SYNC, FENCE):
            if not passes(copy, base / 'out', test):
                print(f'FAIL: {test} does not pass on the unmutated sources')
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
        print(f'PASS: all {len(MUTANTS)} frame ledger mutants killed')
        return 0


if __name__ == '__main__':
    sys.exit(main())
