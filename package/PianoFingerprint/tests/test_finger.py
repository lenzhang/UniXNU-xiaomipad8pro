# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""PianoFingerprint.cpp against a small QTEE on this computer (finger_host.cpp), plain and with ASan/UBSan. --mutants also builds broken
copies of the driver and fails if one passes. Apple silicon or arm64 Linux: the driver has arm64 instructions."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import os
import platform
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
KEXT, PACKAGE = HERE.parent, HERE.parents[1]
FAKED = ['IOKit/' + n for n in ('IOBufferMemoryDescriptor.h', 'IODeviceMemory.h', 'IOLib.h', 'IOMemoryDescriptor.h', 'IOReturn.h',
         'IOService.h', 'IOSubMemoryDescriptor.h', 'IOUserClient.h', 'IOWorkLoop.h')] + [
         'kern/clock.h', 'kern/thread.h', 'libkern/libkern.h', 'PianoRpmhVote.h', 'PianoScmLock.h', 'PianoIrq.h', 'PianoScmBridge.h', 'CmdDb.h']
PLAIN, SANITIZED = ['-O1'], ['-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all']

# (name, file, text, replacement); several texts and their replacements as tuples
DRIVER, RULE = 'PianoFingerprint.cpp', 'FingerEvidence.h'
MUTANTS = [
    ('a match without evidence', DRIVER, 'if (!matched)\n        return kIOReturnNotPermitted;', ''),
    ('a shared buffer is evidence', DRIVER, ('if (h && w->shm[h].shadowVa) {\n                memcpy(w->shm[h].shadowVa, w->shm[h].va, w->shm[h].bytes);',
      '            if (w->shm[h].shadowVa) {\n                memcpy(w->shm[h].va, w->shm[h].shadowVa, w->shm[h].bytes);'),
     ('if (h) {\n                if (w->shm[h].shadowVa) memcpy(w->shm[h].shadowVa, w->shm[h].va, w->shm[h].bytes);',
      '            {\n                if (w->shm[h].shadowVa) memcpy(w->shm[h].va, w->shm[h].shadowVa, w->shm[h].bytes);')),
    ('the password is not asked', DRIVER, 'if (piano_aks_finger_state(req->uid) & (PIANO_AKS_FINGER_NEEDS_PASSWORD | PIANO_AKS_FINGER_LOCKED_OUT))', 'if (false)'),
    ('a dead program\'s call stays open', DRIVER, 'if (w->callbackPending && w->pendingOwner == owner) {', 'if (false) {'),
    ('another program\'s call is ended', DRIVER, 'if (w->callbackPending && w->pendingOwner == owner) {', 'if (w->callbackPending) {'),
    ('anyone answers', DRIVER, ' || w->pendingOwner != owner) {\n        IOLockUnlock(fTeeLock);\n        return kIOReturnNotReady;', ') {\n        IOLockUnlock(fTeeLock);\n        return kIOReturnNotReady;'),
    ('objects outlive their program', DRIVER, '                w->remotes[i].orphan = true;\n', ''),
    ('released twice', DRIVER, '        remoteRemove(w, owner, req->cxt);\n', ''),
    ('memory in use is freed', DRIVER, 'b.inUse && b.dead && !b.refs', 'b.inUse && b.dead'),
    ('a dead program\'s memory stays', DRIVER, 'b.inUse && b.dead && !b.refs', 'false'),
    ('mapping ids run out', DRIVER, '                w->mapOwner[at] = 0u;\n', '                ;\n'),
    ('an id is free at the first release', DRIVER, 'n = static_cast<uint8_t>(taken ? n + 1u : n - 1u);', 'n = taken ? n : 0u;'),
    ('an id of memory that is gone is used again', DRIVER, 'if (w->mapOwner[at])\n', 'if (w->mapOwner[at] && w->mapOwner[at] != kStaleMap)\n'),
    ('a program frees what QTEE holds', DRIVER, 'gTeeWork->shm[handle].owner = nullptr;\n    tidyTee();', 'freeShm(gTeeWork->shm[handle]);'),
    ('memory goes back in the middle of a call', DRIVER, 'if (!w->ready || w->failed || w->callbackPending)\n', 'if (!w->ready || w->failed)\n'),
    ('memory goes back after a failed call', DRIVER, 'if (!w->ready || w->failed || w->callbackPending)\n', 'if (!w->ready || w->callbackPending)\n'),
    ('only a timeout has no end', DRIVER, 'st == Sm8750ScmTimeout || st == Sm8750ScmWaitqError || st == Sm8750ScmIoError', 'st == Sm8750ScmTimeout'),
    ('memory without a bridge goes back', DRIVER, '        buf.inUse = false;\n        gTeeWork->shm[slot] = buf;\n        gTeeWork->failed = true;\n', '        releaseContig(buf);\n'),
    ('a bridge without a handle is forgotten', DRIVER, 'int kept = gTeeWork->bridges && !b.bridgeHandle;', 'int kept = 0;'),
    ('another program\'s memory', DRIVER, 'gTeeWork->shm[handle].inUse && gTeeWork->shm[handle].owner == owner) {', 'gTeeWork->shm[handle].inUse) {'),
    ('another program frees it', DRIVER, ' || gTeeWork->shm[handle].owner != owner) {', ') {'),
    ('a late close turns the sensor off', DRIVER, 'if (fPowered && fSensorOwner == owner) {', 'if (fPowered) {'),
    ('outputs beyond the page', DRIVER, 'if (d.size > PIANO_FP_TEE_INLINE_BYTES - obOff) {', 'if (obOff + d.size > PIANO_FP_TEE_INLINE_BYTES) {'),
    ('the image\'s memory is not shown', DRIVER, ' || gBootSlabs[1].mem || gBootSlabs[2].mem', ''),
    ('the big memory stays', DRIVER, '        gBootSlabs[b.slabIndex].busy = false;\n        dropIdleSlabs();\n', '        gBootSlabs[b.slabIndex].busy = false;\n'),
    ('an old token counts', RULE, '!tokenWasEmpty_ || ', ''),
    ('no token counts', RULE, ' || empty(c.buffer, kTokenSid, 8) ||\n            empty(c.buffer, kTokenTime, 8)', ''),
    ('a retry is a match', RULE, 'if (status != 0 || ', 'if ('),
    ('any command is an event', RULE, 'else if (command_ == kCmdEvent && ', 'else if ((command_ = kCmdEvent) && '),
    ('an enrolment is a match', RULE, ' || (operation != 1 && operation != 2)', ''),
    ('no picture is needed', RULE, '!(word(c.buffer, kAtMask) & kImageResult) || ', ''),
    ('any account\'s finger', RULE, 'word(c.buffer, kAtMatchGroup) != group_ || ', ''),
    ('an account of Android', RULE, ' || group_ >> 28 != kAccountPrefix >> 28', ''),
    ('a match stays good', RULE, 'nowUs < untilUs_ && ', ''),
    ('any process', RULE, 'pid == pid_ && ', ''),
    ('vouches for another account', RULE, ' && matchedAccount_ == account', ''),
    ('good twice', RULE, 'matchedAccount_ == account;\n        matched_ = false;', 'matchedAccount_ == account;'),
    ('the last try still counts', RULE, '            matched_ = false;\n            group_ = c.buffer', '            group_ = c.buffer'),
    ('a mistaken touch counts', RULE, 'c.buffer[kAtMistaken] ? Said::nothing : Said::missed', 'Said::missed'),
    ('misses do not count', RULE, 'c.buffer[kAtMistaken] ? Said::nothing : Said::missed', 'Said::nothing'),
]


def build(where, flags, change=None):
    where.mkdir()
    fakes = where / 'fakes'
    for name in FAKED:
        (fakes / name).parent.mkdir(parents=True, exist_ok=True)
        (fakes / name).write_text('#include "FingerHost.h"\n')
    source = where / 'kext'
    (source / 'tests').mkdir(parents=True)
    for name in ('PianoFingerprint.cpp', 'PianoFingerprintABI.h', 'FingerEvidence.h', 'tests/FingerHost.h', 'tests/finger_host.cpp'):
        shutil.copy(KEXT / name, source / name)
    # macOS does not let a program read the cache line's size.
    driver = source / 'PianoFingerprint.cpp'
    driver.write_text(driver.read_text().replace('__asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));', 'ctr = 4u << 16;'))
    if change:
        _, name, text, other = change
        code = (source / name).read_text()
        for a, b in zip(*((text, other) if isinstance(text, tuple) else ((text,), (other,)))):
            if code.count(a) != 1:
                raise SystemExit(f'mutant {change[0]!r}: its text is there {code.count(a)} times')
            code = code.replace(a, b)
        (source / name).write_text(code)
    includes = [f'-I{d}' for d in (fakes, source / 'tests', source, PACKAGE / 'PianoKeyboard', PACKAGE / 'PianoPower', PACKAGE / 'AppleKeyStoreState')]
    warn = ['-Wall', '-Wextra', '-Wno-unused-parameter', '-Wno-unused-function', '-Wno-overloaded-virtual', '-Wno-missing-field-initializers']
    codec, program = where / 'codec.o', where / 'test'
    subprocess.run([os.environ.get('CC', 'cc'), *flags, '-c', PACKAGE / 'PianoKeyboard/QcomTeeMsg.c', '-o', codec], check=True)
    result = subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', *flags, *warn, *includes, source / 'tests/finger_host.cpp', codec, '-o', program],
                            text=True, capture_output=True)
    if result.returncode:
        raise SystemExit(f'{change and change[0]}:\n{result.stderr[-4000:]}')
    return program


def passes(program):
    return subprocess.run([program], text=True, capture_output=True, timeout=120)


def main():
    if platform.machine() not in ('arm64', 'aarch64'):
        print('SKIP PianoFingerprint host test (arm64 instructions)')
        return
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        for name, flags in (('plain', PLAIN), ('sanitized', SANITIZED)):
            result = passes(build(root / name, flags))
            if result.returncode:
                raise SystemExit(f'{name}: {result.stdout}{result.stderr[-4000:]}')
        print(result.stdout, end='')
        if '--mutants' in sys.argv:
            def survives(at):
                return passes(build(root / f'm{at}', PLAIN, MUTANTS[at])).returncode == 0
            with ThreadPoolExecutor(4) as pool:
                alive = [MUTANTS[i][0] for i, yes in enumerate(pool.map(survives, range(len(MUTANTS)))) if yes]
            if alive:
                raise SystemExit('broken drivers that pass: ' + ', '.join(alive))
            print(f'{len(MUTANTS)} broken drivers found')


if __name__ == '__main__':
    main()
