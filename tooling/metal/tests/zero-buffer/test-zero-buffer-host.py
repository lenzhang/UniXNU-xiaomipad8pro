#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""W-258: zero-size buffer requests, from the log line down to the kernel's user client. Host only.

    python3 test-zero-buffer-host.py [--only PART ...] [--direct DIR] [--require-quiet]

DIR is the Direct driver's source directory to replay (default: this tree's tooling/metal/c179/direct). --require-quiet fails while
the driver still records an empty no-copy request as a failure. Parts: parser, direct, kernel (all three by default) and reference,
which asks this Mac's own Metal the same questions.
"""
import argparse
import concurrent.futures
import importlib.util
import re
import subprocess
import sys
import tempfile
import types
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[3]
sys.dont_write_bytecode = True
sys.path.insert(0, str(HERE))
import zero_events  # noqa: E402

BOOTS = [zero_events.when(t) for t in ('2026-12-27 01:16:08', '2026-12-27 01:19:05', '2026-12-27 01:34:28')]
FAIL = 'F  WindowServer[%d:2b0] [com.unixnu.piano.direct:failure] direct-failure %s'
HOLD = 'Df WindowServer[%d:566] [com.unixnu.piano.direct:submit] native-metal direct: display_hold_lifecycle ' \
       'taken=%d ended=%d refused=0 failed=0 strays=0 errors=%d slow=0'
NO_COPY = 'reason=creation_buffer_refused count=%d op=newBufferNoCopy storage=shared size=%d detail=%s'
INVALID = 'invalid Direct no-copy host range'


def equal(got, want, what):
    if got != want:
        raise SystemExit(f'FAIL {what}: {got!r}, expected {want!r}')


def log(*rows):
    return [f'2026-12-27 01:{minute:02}:{second:02}.000 {text}' for minute, second, text in rows]


def verdicts(lines, **kw):
    return [row['verdict'] for row in zero_events.report(lines, **kw)['events']]


def parser_tests():
    lines = (HERE / 'fixtures/step95-pad2.log').read_text().splitlines()
    console = (HERE / 'fixtures/step95-pad2-boot3.console').read_text()
    result = zero_events.report(lines, console, BOOTS)
    events = result['events']
    equal([(e['time'][11:], e['process'], e['pid'], e['verdict'], e['boot_offset_s'], e['frames_after'], e['display']) for e in events],
          [('01:16:18.131', 1, 183, 'empty-request', 10.1, 884, 'went on'),
           ('01:19:15.543', 2, 184, 'empty-request', 10.5, 1629, 'went on'),
           ('01:34:37.520', 3, 184, 'empty-request', 9.5, 1242, 'went on')], 'Step 95 events')
    equal([(e['count_least'], e['count_most'], e['exact_at']) for e in events], [(1, 9, None)] * 3, 'Step 95 counts')
    equal([e['kernel'] for e in events], [None, None, {'places_refused': 0, 'tables_refused': 0, 'loginwindow_ms': 11129}], 'kernel')
    equal([e['process'] for e in zero_events.report(lines)['events']], [1, 2, 3], 'the reused pid without boot times')
    # A tablet that waits for the password shows thousands of frames before the event.
    waited = zero_events.report((HERE / 'fixtures/step95v-pad1.log').read_text().splitlines())['events']
    equal([(e['frames_before'], e['display']) for e in waited], [(1902, 'went on'), (2115, 'went on'), (2042, 'went on'),
                                                                 (2329, 'went on')], 'Step 95v events')
    # Summary lines give the exact count, also where another refusal shares the process.
    old = zero_events.report((HERE / 'fixtures/step92d-pad1.log').read_text().splitlines())['events']
    equal([(e['verdict'], e['exact_at'] and e['exact_at'][1]) for e in old],
          [('empty-request', 1), ('other-refusal', 3), ('empty-request', 1), ('other-refusal', 4), ('empty-request', 1)], 'Step 92d')

    first, pid = 'first ', 184
    empty = FAIL % (pid, first + NO_COPY % (1, 0, INVALID))
    equal(verdicts(log((1, 0, empty))), ['empty-request'], 'empty')
    equal(verdicts(log((1, 0, FAIL % (pid, first + NO_COPY % (1, 4096, INVALID))))), ['invalid-range'], 'adjacent size')
    equal(verdicts(log((1, 0, FAIL % (pid, first + NO_COPY % (1, 2**64 - 1, INVALID))))), ['invalid-range'], 'overflow')
    for detail in ('PianoA830 render BoImport: Unknown error: -536870210', 'PianoA830 BoImport (0xe00002be)'):
        equal(verdicts(log((1, 0, FAIL % (pid, first + NO_COPY % (1, 16384, detail))))), ['table-or-memory'], detail)
    many = zero_events.report(log((1, 0, empty), (2, 0, FAIL % (pid, 'milestone ' + NO_COPY % (10, 0, INVALID)))))['events']
    equal([(e['count_least'], e['count_most']) for e in many], [(10, 99)], 'milestone')
    # The next boot's event comes before its first hold line, under the old pid.
    reused = zero_events.report(log((1, 0, HOLD % (pid, 5000, 5000, 0)), (3, 0, empty), (3, 4, HOLD % (pid, 200, 200, 0))))
    equal((reused['processes'], reused['events'][0]['process'], reused['events'][0]['frames_before']), (2, 2, None), 'reused pid')
    stuck = zero_events.report(log((1, 0, HOLD % (pid, 5, 5, 0)), (1, 1, empty), (1, 2, HOLD % (pid, 5, 5, 0))))['events']
    equal([e['display'] for e in stuck], ['stopped'], 'stopped display')
    worse = zero_events.report(log((1, 0, HOLD % (pid, 5, 5, 0)), (1, 1, empty), (1, 2, HOLD % (pid, 9, 9, 1))))['events']
    equal([e['display'] for e in worse], ['bad'], 'display errors')
    with tempfile.TemporaryDirectory() as directory:
        for name, text, want in (('empty', '', 2), ('good', '\n'.join(lines), 0),
                                 ('other', '\n'.join(log((1, 0, HOLD % (pid, 5, 5, 0)), (1, 1, FAIL % (
                                     pid, first + NO_COPY % (1, 4096, INVALID))))), 3)):
            path = Path(directory) / name
            path.write_text(text)
            equal(subprocess.run([sys.executable, HERE / 'zero_events.py', path], capture_output=True).returncode, want, f'exit {name}')
    print('PASS: parser')


def cut(text, start, what):
    """The definition that begins at `start` and ends at the first line that is only a closing brace."""
    at = text.find(start)
    if at < 0 or text.find(start, at + 1) >= 0:
        raise SystemExit(f'FAIL: {what} is not in the driver exactly once')
    return text[at:text.index('\n}\n', at) + 3]


def run(command, what, **kw):
    result = subprocess.run([str(c) for c in command], capture_output=True, text=True, **kw)
    if result.returncode:
        raise SystemExit(f'FAIL {what}: exit {result.returncode}\n{result.stdout[-3000:]}{result.stderr[-3000:]}')
    return result.stdout


def replay(command, what):
    output = run(command, what)
    print(output, end='')
    if f'PASS: {what}' not in output:
        raise SystemExit(f'FAIL {what}: no PASS line')


def direct_replay(direct, quiet, out):
    (out / 'driver_makemetal.inc').write_text(cut((direct / 'DirectMetal.inc').read_text(),
        'template<typename Result, typename Fn>\nstatic Result makeMetal(NSError** error, NSString* domain,\n', 'makeMetal'))
    (out / 'driver_nocopy.inc').write_text(cut((direct / 'DirectDevice.inc').read_text(),
        '- (id<MTLBuffer>)newBufferWithBytesNoCopy:(void*)address', 'newBufferWithBytesNoCopy'))
    run(['xcrun', 'clang++', '-std=c++23', '-fobjc-arc', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
         '-Wno-unused-function', '-Wno-gnu-statement-expression', '-fsanitize=address,undefined', '-I', out, '-I', direct,
         HERE / 'direct_replay.mm', direct / 'DirectFailureAccounting.cpp', '-framework', 'Foundation', '-framework', 'Metal',
         '-o', out / 'direct'], 'direct build')
    replay([out / 'direct', *(['quiet'] if quiet else [])], 'direct replay')


def kernel_replay(out):
    script = ROOT / 'package/PianoA830/adreno830/tests/run-host-tests.py'
    spec = importlib.util.spec_from_file_location('a830_host_tests', script)
    host = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(host)
    runner = host.Runner(types.SimpleNamespace(out=out / 'kernel', plain=False, macos=True, unixnu=host.ROOT.parent))
    flags = ['-O0' if flag == '-O2' else flag for flag in runner.flags]
    sources, kinds = host.KNOWN['test_userclient'][:2]
    kits = [item for kit in ('ArmSmmu4K', 'AdrenoPM4') for item in ('-I', runner.kits / kit)]

    def compile_one(source):
        target = out / 'kernel' / f'{source.stem}.o'
        run(['xcrun', 'clang++', '-std=c++23', *flags, '-DADRENO830_HOST_TEST', *runner.includes, *kits, '-I',
             host.ROOT / 'platform/sm8750', '-c', source, '-o', target], f'kernel build of {source.name}')
        return target

    with concurrent.futures.ThreadPoolExecutor(4) as pool:
        objects = list(pool.map(compile_one, [HERE / 'kernel_replay.cpp', *(host.ROOT / s for s in sources)]))
    binary = out / 'kernel/zero'
    run(['xcrun', 'clang++', *flags, *objects, *runner.host_objects(kinds, flags), '-o', binary], 'kernel link')
    replay([binary], 'kernel replay')


def reference(out):
    run(['xcrun', 'clang++', '-std=c++20', '-fobjc-arc', HERE / 'metal_reference.mm', '-framework', 'Foundation', '-framework', 'Metal',
         '-o', out / 'reference'], 'reference build')
    result = subprocess.run([out / 'reference'], capture_output=True, text=True)
    print(result.stdout, end='')
    if result.returncode not in (0, 77):
        raise SystemExit('FAIL reference')


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--direct', type=Path, default=ROOT / 'tooling/metal/c179/direct')
    parser.add_argument('--require-quiet', action='store_true')
    parser.add_argument('--only', nargs='+', choices=('parser', 'direct', 'kernel', 'reference'), default=['parser', 'direct', 'kernel'])
    args = parser.parse_args()
    if 'parser' in args.only:
        parser_tests()
    with tempfile.TemporaryDirectory() as directory:
        out = Path(directory)
        if 'direct' in args.only:
            direct_replay(args.direct.resolve(), args.require_quiet, out)
        if 'kernel' in args.only:
            kernel_replay(out)
        if 'reference' in args.only:
            reference(out)
    print(f'PASS: zero-size buffer requests ({", ".join(args.only)})')


if __name__ == '__main__':
    main()
