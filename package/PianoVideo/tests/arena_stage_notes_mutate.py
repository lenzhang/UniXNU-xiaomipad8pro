#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Mutation check for the stage notes of a fresh session backing (VideoArena.h arenaStage, REA-arena-boot-hang §5 item 3).

A RAM boot's console names the step an arena stalled in by its last "arena-stage:" line, and tests/arena_pages_host.cpp
(section e) compares every line of a fresh backing, of a parked one and of each refusal with one written out by hand. Each
arenaStage<Notes>(...) call in VideoArena.h is one of those lines, and so is the first line's arenaStagePool<Notes>(...),
which carries the free pool's counts (REA-arena-alloc-list-stall). The script replaces each in turn with `(void)0;`, builds
the host test against the mutant in a scratch copy of the headers (tests/run-bringup-host.sh's flags) and fails if any
mutant still passes, if the unmutated test does not pass, or if a mutant does not build.

It then makes mutants of the kext itself: the page-list grab without KMA_NOPAGEWAIT (PianoVideo.cpp KernelPageApi::pages),
the word the r5u9y pad2 boot froze on, and the page unlink with no write (KernelPageApi::unlink), the missing step of the r5u9y
20:14 panic (vm_page_wire on a page still chained through vmp_snext). The kext is not compiled on the host, so the test pins
those calls by their text, and it must fail when either changes; and one mutant of the arena itself: the wire loop without its
api.unlink(p), which the double's one-link-field wire() must kill. Run it after changing VideoArena.h, PianoVideo.cpp's grab or
unlink, or the test:

    python3 package/PianoVideo/tests/arena_stage_notes_mutate.py
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

TESTS = Path(__file__).resolve().parent
VIDEO = TESTS.parent
PACKAGE = VIDEO.parent
REPO = PACKAGE.parent
HEADER = VIDEO / 'VideoArena.h'
CALL = re.compile(r'arenaStage(?:Pool)?<Notes>\([^;]*\);')
GRAB = 'vm_page_alloc_list(n, kPageListZero | kPageListNoPageWait, &list)'
WAITING = 'vm_page_alloc_list(n, kPageListZero, &list)'
DROPPED = f'occurrences(kext, "{GRAB}") == 1'   # what the test prints when the kext's call has lost the flag
UNLINK = 'static void unlink(Page *page) { *reinterpret_cast<Page *volatile *>(page) = nullptr; }'
NO_UNLINK = 'static void unlink(Page *page) { (void)page; }'
LOST_UNLINK = f'occurrences(kext, "{UNLINK}") == 1'   # what the test prints when the kext's unlink has lost its write
WALK = '      api.unlink(p);\n'
FLAGS = ['-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-fno-sanitize-recover=all']


def build_and_run(tree):
    """run-bringup-host.sh's build of arena_pages_host over the scratch tree `tree` (a copy of the headers under package/)."""
    gen = tree / 'gen'
    subprocess.run([sys.executable, str(REPO / 'tooling/firmware/make-fwset-header.py'), '--out-dir', str(gen)],
                   check=True, stdout=subprocess.DEVNULL)
    root = tree / 'package'
    tables = tree / 'PianoFwSets.o'
    binary = tree / 'arena_pages_host'
    cc, cxx = os.environ.get('CC', 'cc'), os.environ.get('CXX', 'c++')
    built = subprocess.run([cc, '-std=c11', *FLAGS, '-I', str(gen), '-c', str(gen / 'PianoFwSets.c'), '-o', str(tables)],
                           capture_output=True, text=True)
    if not built.returncode:
        built = subprocess.run([cxx, '-std=c++20', *FLAGS, '-I', str(root / 'PianoVideo'), '-I', str(root / 'PianoVideo/vt'),
                                '-I', str(root / 'include'), '-I', str(gen),
                                str(root / 'PianoVideo/tests/arena_pages_host.cpp'), str(tables), '-o', str(binary)],
                               capture_output=True, text=True)
    if built.returncode:
        return 'build failed: ' + built.stderr.strip().splitlines()[-1]
    ran = subprocess.run([str(binary)], capture_output=True, text=True, timeout=300)
    if ran.returncode == 0:
        return 'survived'
    return 'killed: ' + ran.stdout.strip().splitlines()[-1]


def main():
    source = HEADER.read_text()
    calls = list(CALL.finditer(source))
    if not calls:
        print(f'FAIL: no arenaStage<Notes>(...) call in {HEADER}')
        return 1
    failures = []
    with tempfile.TemporaryDirectory() as temporary:
        base = Path(temporary)
        package = base / 'package'
        shutil.copytree(VIDEO, package / 'PianoVideo', ignore=shutil.ignore_patterns('fixtures'))
        shutil.copytree(PACKAGE / 'include', package / 'include')
        (package / 'common').mkdir()
        shutil.copy(PACKAGE / 'common/PianoIrq.h', package / 'common/PianoIrq.h')
        header = package / 'PianoVideo/VideoArena.h'
        verdict = build_and_run(base)
        if verdict != 'survived':
            print(f'FAIL: the unmutated test does not pass: {verdict}')
            return 1
        for n, call in enumerate(calls, 1):
            header.write_text(source[:call.start()] + '(void)0;' + source[call.end():])
            verdict = build_and_run(base)
            line = source.count('\n', 0, call.start()) + 1
            print(f'mutant {n} of {len(calls)} (VideoArena.h:{line}): {verdict}')
            if verdict == 'survived':
                failures.append(f'VideoArena.h:{line}: the test passes without "{call.group(0)}"')
            elif verdict.startswith('build failed'):
                failures.append(f'VideoArena.h:{line}: {verdict}')
        # The kext's grab as it was on r5u9y: KMA_ZERO alone, which waits in the free pool's dry state. The test reads the
        # kext's text, so this must fail it; a pass would mean a boot could freeze again with no host test to say so.
        header.write_text(source)
        kext = package / 'PianoVideo/PianoVideo.cpp'
        kext_source = kext.read_text()
        kext.write_text(kext_source.replace(GRAB, WAITING))
        verdict = build_and_run(base)
        print(f"the kext's grab without KMA_NOPAGEWAIT (PianoVideo.cpp): {verdict}")
        if not verdict.startswith('killed: ') or not verdict.rstrip().endswith(DROPPED):
            failures.append(f'PianoVideo.cpp: the grab without KMA_NOPAGEWAIT {verdict}; want it killed at "{DROPPED}"')
        # The kext's unlink with no write: the pin on its text must fail the test.
        kext.write_text(kext_source.replace(UNLINK, NO_UNLINK))
        verdict = build_and_run(base)
        print(f"the kext's unlink without its write (PianoVideo.cpp): {verdict}")
        if not verdict.startswith('killed: ') or not verdict.rstrip().endswith(LOST_UNLINK):
            failures.append(f'PianoVideo.cpp: the unlink without its write {verdict}; want it killed at "{LOST_UNLINK}"')
        # The arena that wires a page still on the list: the double's wire() sees the link and fails the case.
        kext.write_text(kext_source)
        if source.count(WALK) != 1:
            failures.append('VideoArena.h: the wire loop has no single api.unlink(p) line to mutate')
        else:
            header.write_text(source.replace(WALK, ''))
            verdict = build_and_run(base)
            print(f'the arena wires without unlinking (VideoArena.h): {verdict}')
            if not verdict.startswith('killed: '):
                failures.append(f'VideoArena.h: the wire loop without api.unlink(p) {verdict}')
    for failure in failures:
        print('FAIL: ' + failure)
    if failures:
        return 1
    print(f'arena stage notes mutation PASS: {len(calls)} notes, and arena_pages_host fails without each one')
    print("arena grab flag mutation PASS: arena_pages_host fails when the kext's grab drops KMA_NOPAGEWAIT")
    print("arena unlink mutation PASS: arena_pages_host fails when the kext's unlink or the arena's api.unlink(p) goes")
    return 0


if __name__ == '__main__':
    sys.exit(main())
