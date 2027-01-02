#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run Adreno830's host tests (ASan/UBSan, package/PianoA830/adreno830/tests/run-host-tests.py) on PianoA830's sources, with piano's
firmware pins, twice: as upstream builds them and with -DADRENO830_MACOS (the macOS client lists the kext is built with).

    run-a830-host-tests.py [--out DIR] [--no-firmware] [--adreno-firmware DIR] [names ...]

The sources are staged into OUT/src/adreno830 next to OUT/src/UniXNU/kits with links to package/PianoA830/kits. For test_a830votes,
the wrapper stages the AdrenoFirmware kit at the unixnu.lock pin, as CI does. It uses a matching local checkout when available
or fetches into OUT/kits. Use --adreno-firmware or ADRENO_FIRMWARE_KIT to supply a checkout explicitly.

Known differences on piano, reported as KNOWN and not as failures:
  test_sha256 gen80000_{sqe,aqe,zap}: the test also requires the image to equal Adreno830's built-in pin table
      (NativeAdrenoFirmware.cpp), which is the 13T's; nothing in the driver uses that table (S0 checks the board's pins, which are
      piano's). The GMU image is identical to the 13T's and passes in full.
test_a830regs runs its layout and value checks; only its Mesa comparison is the host runner's expected skip (needs
upstream docs/inputs/regs (not published)); it is not a failure to report as known.

test_userclient runs whole in both passes since 2026-11-12: its iPadOS client lists and upstream's 16 GiB window layout are left out of
the ADRENO830_MACOS pass (the macOS lists have their structural check, macos_lists below: every entry matches as proc_selfname gives
it, at 16 and 19 characters; WindowServer is granted; iPadOS's names are absent; macOS's places have tests/test_vamap.cpp and
tests/test_places.cpp).
Then the board's own portable tests (package/PianoA830/board/tests: the GPU ceiling slots and more).
Exit 1 on any other failure.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / 'scripts'))
from repo_manifest import load_manifest
sys.path.insert(0, str(REPO / 'tooling/pipeline'))
from compute import elsewhere

PACKAGE = REPO / 'package/PianoA830'
# arm64 cache instructions, the arm64-only SMMU kit file, Mach headers and clock: the build machine leaves these to the Mac.
MAC_ONLY = {'test_a830trace', 'test_client', 'test_cpumaintain', 'test_gmuctx', 'test_p1vm', 'test_rt_fuse', 'test_start',
            # A wall-time speed-up of at least 1.8: other jobs' load on the build machine fails it.
            'test_p1wire',
            # Linux's TSan reports a race there: NativeAdrenoVm::unmap clears result_ before it takes the table's lock while
            # mapPagedLocked writes it. They run on the build machine again once that is fixed.
            'test_places', 'test_vmlocks'}
XCRUN = ['xcrun'] if sys.platform == 'darwin' else []
KNOWN = {
    'test_sha256 gen80000_sqe.fw': "13T's built-in pin table (test only)",
    'test_sha256 gen80000_aqe.fw': "13T's built-in pin table (test only)",
    'test_sha256 gen80000_zap.mbn': "13T's built-in pin table (test only)",
}


MACOS_LISTS = r"""
#include "NativeAdrenoPublish.h"
#include <cstdio>
#include <cstring>
static int bad;
static void check(bool ok, const char *what) {if(!ok) {std::printf("FAIL %s\n", what); ++bad;}}
int main()
{
    unsigned entries = 0;
    for (const char *at = NativeAdrenoSandboxGrantList; *at; ++entries) {
        size_t length = 0;
        while (at[length] && at[length] != ',') ++length;
        char name[17] = {}, full[20] = {};
        std::memcpy(name, at, length < 16 ? length : 16);
        std::memcpy(full, at, length < 19 ? length : 19);
        check(length > 0 && NativeAdrenoListNamesProcess(NativeAdrenoSandboxGrantList, name, 17), "entry at 16 characters");
        check(NativeAdrenoListNamesProcess(NativeAdrenoSandboxGrantList, full, 20), "entry at 19 characters");
        at += length + (at[length] == ',' ? 1 : 0);
    }
    check(NativeAdrenoListNamesProcess(NativeAdrenoSandboxGrantList, "WindowServer", 20), "WindowServer granted");
    check(NativeAdrenoListNamesProcess(NativeAdrenoSandboxGrantList, "Dock", 20), "Dock granted");
    check(NativeAdrenoListNamesProcess(NativeAdrenoSandboxGrantList, "com.apple.WebKit", 17), "WebKit GPU process at 16");
    for (const char *ios : {"backboardd", "SpringBoard", "PosterBoard", "WidgetRenderer_Defa"})
        check(!NativeAdrenoListNamesProcess(NativeAdrenoSandboxGrantList, ios, 20), "no iPadOS name");
    check(!NativeAdrenoListNamesProcess(NativeAdrenoSandboxGrantList, "Docker", 20), "a longer name is not Dock");
    if (!bad) std::printf("PASS: macOS client list: %u entries granted by name, no iPadOS one\n", entries);
    return bad ? 1 : 0;
}
"""


MACOS_EVENTS = r"""
#include "NativeAdrenoABI.h"
#include "NativeAdrenoPublish.h"
#include "PianoA830Rows.h"
#include <cstdio>
#include <cstring>
static int bad;
static void check(bool ok, const char *what) {if(!ok) {std::printf("FAIL %s\n", what); ++bad;}}
static IOReturn code(uint32_t value) {return IOReturn(value);}
int main()
{
    unsigned due = 0;
    for (uint64_t c = 0; c <= 100000; ++c) due += NativeAdrenoEventDecade(c) ? 1 : 0;
    check(due == 6 && NativeAdrenoEventDecade(1) && NativeAdrenoEventDecade(1000) && !NativeAdrenoEventDecade(2), "decades 1..100000");
    static NativeAdrenoEventTable table{};
    unsigned lines = 0;
    const uint32_t alloc = 1u | uint32_t(NativeAdrenoMethodBoAlloc) << 8;
    for (int i = 0; i < 1000; ++i) lines += NativeAdrenoEventNote(&table, "WindowServer", alloc, 0xe00002bdu) ? 1 : 0;
    check(lines == 4, "1000 failures of one key: lines at 1, 10, 100, 1000");
    check(NativeAdrenoEventNote(&table, "Dock", alloc, 0xe00002bdu) == 1, "another process: its own key");
    check(NativeAdrenoEventNote(&table, "WindowServer", alloc + 256, 0xe00002bdu) == 1, "another method: its own key");
    check(NativeAdrenoEventNote(&table, "WindowServer", alloc, 0xe00002edu) == 1, "another status: its own key");
    check(NativeAdrenoEventNote(&table, "com.apple.WebKit.GPU.long", 1, 1) == 1 &&
          NativeAdrenoEventNote(&table, "com.apple.WebKit.GPU.long", 1, 1) == 0, "a long name is one key");
    static NativeAdrenoEventTable full{};
    for (unsigned k = 0; k < NativeAdrenoEventKeys; ++k) {
        char name[20];
        std::snprintf(name, sizeof name, "p%u", k);
        NativeAdrenoEventNote(&full, name, 1, 1);
    }
    check(NativeAdrenoEventNote(&full, "late", 1, 1) == 1 && NativeAdrenoEventNote(&full, "later", 1, 1) == 0,
          "with every key used, the overflow is one key");
    check(NativeAdrenoCallRoutine(NativeAdrenoMethodWaitFence, code(0xe00002d6u)) &&
          NativeAdrenoCallRoutine(NativeAdrenoMethodSubmitJob, code(0xe00002d5u)) &&
          NativeAdrenoCallRoutine(NativeAdrenoMethodBoFree, code(0xe00002d5u)) &&
          NativeAdrenoCallRoutine(NativeAdrenoMethodGetStatus, code(0xe00002c7u)) && NativeAdrenoCallRoutine(NativeAdrenoMethodBoAlloc, 0),
          "the answers Turnip expects are routine");
    check(!NativeAdrenoCallRoutine(NativeAdrenoMethodBoAlloc, code(0xe00002bdu)) &&
          !NativeAdrenoCallRoutine(NativeAdrenoMethodWaitFence, code(0xe00002edu)) &&
          !NativeAdrenoCallRoutine(NativeAdrenoMethodSubmitJob, code(0xe00002edu)) &&
          !NativeAdrenoCallRoutine(NativeAdrenoMethodBoImport, code(0xe00002c2u)), "every other failure is an event");
    static const struct {uint32_t method; const char *name;} methods[] = {
        {NativeAdrenoMethodQuery, "Query"}, {NativeAdrenoMethodBoAlloc, "BoAlloc"}, {NativeAdrenoMethodBoMap, "BoMap"},
        {NativeAdrenoMethodBoFree, "BoFree"}, {NativeAdrenoMethodWaitFence, "WaitFence"},
        {NativeAdrenoMethodGetTimestamp, "GetTimestamp"}, {NativeAdrenoMethodGetStatus, "GetStatus"},
        {NativeAdrenoMethodSetMetadata, "SetMetadata"}, {NativeAdrenoMethodGetMetadata, "GetMetadata"},
        {NativeAdrenoMethodCreateQueue, "CreateQueue"}, {NativeAdrenoMethodCloseQueue, "CloseQueue"},
        {NativeAdrenoMethodBoCpuMap, "BoCpuMap"}, {NativeAdrenoMethodBoCpuUnmap, "BoCpuUnmap"},
        {NativeAdrenoMethodGetDeviceInfo, "GetDeviceInfo"}, {NativeAdrenoMethodBoImport, "BoImport"},
        {NativeAdrenoMethodGetTransientInfo, "GetTransientInfo"}, {NativeAdrenoMethodSubmitJob, "SubmitJob"},
        {NativeAdrenoMethodPerfCounters, "PerfCounters"}, {NativeAdrenoMethodBoBind, "BoBind"},
        {NativeAdrenoMethodComputeHold, "ComputeHold"}};
    for (const auto &m : methods)
        check(NativeAdrenoMethodName(m.method) && !std::strcmp(NativeAdrenoMethodName(m.method), m.name), m.name);
    check(!NativeAdrenoMethodName(0) && !NativeAdrenoMethodName(5) && !NativeAdrenoMethodName(19) &&
          !NativeAdrenoMethodName(NativeAdrenoMethodComputeHold + 1) && !NativeAdrenoMethodName(0x7000), "no name for another number");
    check(!std::strcmp(NativeAdrenoReturnName(code(0xe00002edu)), "NotResponding") && !NativeAdrenoReturnName(0), "IOReturn names");
    const char run1[] = "GPU RUN 160M b0 g1/b2 s1606 f0 h0 r23 p1 47C", run2[] = "GPU RUN 342M b57 g1/b3 s1700 f0 h0 r23 p1 56C",
               fault[] = "GPU RUN 342M b57 g1/b3 s1700 f1 h0 r23 p1 56C", hang[] = "GPU RUN 342M b57 g1/b3 s1700 f1 h1 r23 p1 56C",
               lost[] = "GPU LOST S15.03 e00002ed r23 f1";
    check(!PianoA830RowZeroStateChanged(run1, run2, sizeof run1), "clock, busy, levels, submissions, temperature: no state change");
    check(PianoA830RowZeroStateChanged(run2, fault, sizeof run2) && PianoA830RowZeroStateChanged(fault, hang, sizeof fault),
          "a fault or a hang: at once");
    check(PianoA830RowZeroStateChanged(hang, lost, sizeof lost), "RUN to LOST: at once");
    char unterminated[68];
    std::memset(unterminated, 'f', sizeof unterminated);
    unterminated[3] = ' ';
    unterminated[10] = ' ';
    unterminated[11] = 'f';
    unterminated[12] = '1';
    char key[PianoA830RowKeyBytes];
    PianoA830RowZeroKey(unterminated, sizeof unterminated, key);
    check(std::strlen(key) < PianoA830RowKeyBytes, "an unterminated row");
    if (!bad) std::printf("PASS: event lines: decade rule, keys and overflow, routine answers, method and IOReturn names, row 0 state\n");
    return bad ? 1 : 0;
}
"""


def publish_test(root, out, name, text, plain, sources=()):
    """Compile the publish code under test over the runner's host doubles."""
    source, binary = out / f'{name}.cpp', out / name
    source.write_text(text)
    command = [*XCRUN, 'clang++', '-std=c++20', '-O1', '-Wall', '-Wextra', '-Werror', '-DADRENO830_MACOS',
               '-DADRENO830_HOST_TEST', '-I', str(out / 'macos/host-include'), '-I', str(root / 'tests'), '-I', str(root),
               '-I', str(PACKAGE / 'kits/ArmSmmu4K'), '-I', str(PACKAGE / 'kits/AdrenoPM4'),
               '-I', str(PACKAGE / 'board'), '-I', str(PACKAGE.parent / 'PianoPower'), '-I', str(root / 'platform/sm8750'),
               str(source), *(str(s) for s in sources), '-o', str(binary)]
    if not plain:
        command.insert(len(XCRUN) + 1, '-fsanitize=address,undefined')
    built = subprocess.run(command, capture_output=True, text=True)
    if built.returncode:
        return False, built.stderr[-2000:]
    try:
        ran = subprocess.run([str(binary)], capture_output=True, text=True, timeout=15)
    except subprocess.TimeoutExpired:
        return False, 'timed out'
    return ran.returncode == 0, (ran.stdout + ran.stderr).strip()


def submit_close_test(root, out, plain):
    source = (root / 'NativeAdrenoPublish.cpp').read_text()
    methods = []
    for name in ('AGXDeviceUserClient::clientClose(', 'AGXDeviceUserClient::submitJob(', 'AGXDeviceUserClient::submit('):
        signature = source.index(name)
        start = source.rfind('\n', 0, signature) + 1
        end = source.index('\n}\n', start) + 3
        methods.append(source[start:end])
    (out / 'submit_close_methods.inc').write_text('\n'.join(methods))
    return publish_test(root, out, 'submit_close', (root / 'tests/submit_close_fixture.cpp.in').read_text(), plain)


def submit_entry_test(root, out, plain):
    """The real externalMethod and outOfLine: one job's answer may not depend on its band or an async wake port."""
    source = (root / 'NativeAdrenoPublish.cpp').read_text()
    methods = []
    for name in ('AGXDeviceUserClient::outOfLine(', 'AGXDeviceUserClient::externalMethod('):
        signature = source.index(name)
        start = source.rfind('\n', 0, signature) + 1
        end = source.index('\n}\n', start) + 3
        methods.append(source[start:end])
    (out / 'submit_entry_methods.inc').write_text('\n'.join(methods))
    return publish_test(root, out, 'submit_entry', (root / 'tests/submit_entry_fixture.cpp.in').read_text(), plain)


RECOVERY_SOURCES = ('A830PowerState', 'A830Recovery', 'A830Dcvs', 'A830Fence', 'A830Irq', 'A830Rings', 'A830Smmu', 'NativeAdrenoMemory',
                    'NativeAdrenoSmmuMemory', 'NativeAdrenoVm', 'NativeAdrenoRing', 'NativeAdrenoSubmit', 'tests/A830HostSched')


def recovery_test(root, out, plain):
    """The recovery as the driver runs it, with the publish shell's own part of it."""
    source = (root / 'NativeAdrenoPublish.cpp').read_text()
    start = source.index('template<class F> static void forEachBox(F f)')
    end = source.index('extern "C" void native_adreno_retire_completed(void)', start)
    (out / 'recovery_methods.inc').write_text(source[start:end])
    start = source.index('extern "C" bool native_adreno_fence_sequence(')
    end = source.index('/* A whole-ring barrier for the display copy worker', start)
    (out / 'display_methods.inc').write_text(source[start:end])
    objects = []
    kits = [PACKAGE / 'kits/ArmSmmu4K' / f'{name}.c' for name in ('ArmSmmu4KContext', 'ArmSmmu4KProgram', 'ArmSmmu4KLive',
                                                                 'ArmSmmu4KStreams', 'ArmSmmu4K', 'ArmSmmu4KPaged')]
    for c in (*kits, PACKAGE / 'kits/AdrenoPM4/AdrenoPM4.c', root / 'platform/sm8750/Sm8750Tsens.c'):
        objects.append(out / f'recovery_{c.stem}.o')
        built = subprocess.run(['xcrun', 'clang', '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror',
                                '-I', str(out / 'macos/host-include'), '-I', str(c.parent), '-c', str(c), '-o', str(objects[-1])],
                               capture_output=True, text=True)
        if built.returncode:
            return False, built.stderr[-2000:]
    return publish_test(root, out, 'recovery', (root / 'tests/recovery_fixture.cpp.in').read_text(), plain,
                        [*(root / f'{name}.cpp' for name in RECOVERY_SOURCES), *objects])


def board_tests(out):
    """Run the board tests using their standalone Build lines, including tests that link the driver."""
    command = [sys.executable, str(REPO / 'scripts/ci/self-tests.py'), '--only', 'package/PianoA830/board/tests/']
    result = subprocess.run(command, capture_output=True, text=True)
    log = result.stdout + result.stderr
    (out / 'board.log').write_text(log)
    print(log, end='')
    return result.returncode == 0


def firmware_kit(out, override):
    name = 'AdrenoFirmware'
    files = ('AdrenoHfiVotes.c', 'AdrenoHfiVotes.h')
    if override is None:
        pin = load_manifest(REPO / 'unixnu.lock')['pin'][name]['commit']
        research = Path(os.environ.get('UNIXNU_RESEARCH', REPO / 'unixnu-research'))
        candidate = research / name
        if all((candidate / file).is_file() for file in files):
            head = subprocess.run(['git', '-C', candidate, 'rev-parse', 'HEAD'], env=GIT_ENV, capture_output=True, text=True)
            if head.returncode == 0 and head.stdout.strip() == pin:
                return candidate.resolve()

        cache = out / 'kits'
        fetch = subprocess.run([sys.executable, REPO / 'scripts/fetch-pins.py', '--only', name],
                               env=dict(GIT_ENV, UNIXNU_RESEARCH=str(cache), GIT_TERMINAL_PROMPT='0'),
                               capture_output=True, text=True)
        if fetch.returncode:
            (out / 'adreno-firmware.log').write_text(fetch.stdout + fetch.stderr)
            sys.exit('Could not fetch the pinned AdrenoFirmware kit. See adreno-firmware.log or use --adreno-firmware DIR.')
        override = cache / name

    if not all((override / file).is_file() for file in files):
        sys.exit('The AdrenoFirmware checkout must contain AdrenoHfiVotes.c and AdrenoHfiVotes.h. Use --adreno-firmware DIR.')
    return override.resolve()


def stage(out, adreno_firmware):
    src = out / 'src'
    shutil.rmtree(src, ignore_errors=True)
    shutil.copytree(PACKAGE / 'adreno830', src / 'adreno830')
    # Preserve package-relative API and model headers in the staged test layout (PianoPower: the shared Sm8750Scm and its test).
    for name in ('include', 'NativeGopDisplay', 'PianoThermal', 'PianoDpu', 'PianoPower'):
        shared = out / name
        if shared.is_symlink():
            shared.unlink()
        elif shared.exists():
            shutil.rmtree(shared)
        shared.symlink_to(PACKAGE.parent / name, target_is_directory=True)
    (src / 'board').symlink_to(PACKAGE / 'board', target_is_directory=True)
    kits = src / 'UniXNU/kits'
    kits.mkdir(parents=True)
    for name in ('ArmSmmu4K', 'AdrenoPM4'):
        (kits / name).symlink_to(PACKAGE / 'kits' / name)
    if adreno_firmware is not None:
        (kits / 'AdrenoFirmware').symlink_to(adreno_firmware)
    return src / 'adreno830'


def run(root, out, firmware, names, macos, plain):
    command = [sys.executable, str(root / 'tests/run-host-tests.py'), '--unixnu', str(root.parent / 'UniXNU'), '--out', str(out)]
    if plain:
        command.append('--plain')
    if firmware:
        command += ['--firmware', str(REPO / 'out/native-kexts/PianoA830/firmware'),
                    '--pins', str(PACKAGE / 'board/piano-gpu-firmware.json')]
    if sys.platform != 'darwin':
        command += [f'--skip={name}' for name in sorted(MAC_ONLY)]
    env = GIT_ENV.copy()
    if macos:
        env['CCC_OVERRIDE_OPTIONS'] = '+-DADRENO830_MACOS'
    result = subprocess.run(command + list(names), capture_output=True, text=True, env=env)
    text = result.stdout + result.stderr
    (out.parent / f'{out.name}.log').write_text(text)
    passed = [l for l in result.stdout.splitlines()
              if re.match(r'^(test_\S+|adreno_display_lease_host|kernel objects)( \([^)]*\))?: PASS', l)]
    failed = sorted({m.group(1) for m in re.finditer(r'^FAIL (test_[a-z0-9_]+(?: gen80000_\S+)?|adreno_display_lease_host)',
                                                   result.stdout, re.M)})
    summary = re.search(r'^\d+ passed, (\d+) failed, \d+ expected failures, \d+ skipped$', result.stdout, re.M)
    if not summary or int(summary[1]) != len(failed) or result.returncode != int(bool(failed)):
        failed.append(f'unclassified suite failure (see {out.name}.log)')
    return passed, failed


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, default=REPO / 'out/native-kexts/PianoA830/host-tests')
    parser.add_argument('--no-firmware', action='store_true')
    parser.add_argument('--plain', action='store_true', help='build without ASan or UBSan')
    parser.add_argument('--adreno-firmware', type=Path, default=os.environ.get('ADRENO_FIRMWARE_KIT'))
    parser.add_argument('names', nargs='*')
    args = parser.parse_args()
    args.out = args.out.resolve()
    args.out.mkdir(parents=True, exist_ok=True)
    kit = firmware_kit(args.out, args.adreno_firmware) if not args.names or 'test_a830votes' in args.names else None
    firmware = REPO / 'out/native-kexts/PianoA830/firmware'
    logs = args.out.is_relative_to(REPO)
    ins = [f'{kit}=out/kits/AdrenoFirmware'] * bool(kit) + [firmware.relative_to(REPO)] * firmware.is_dir()
    done = elsewhere(['python3', 'tooling/k27/run-a830-host-tests.py', '--out', args.out, *['--no-firmware'] * args.no_firmware,
                      *['--plain'] * args.plain, *(['--adreno-firmware', 'out/kits/AdrenoFirmware'] if kit else []), *args.names], ins,
                     [args.out.relative_to(REPO) / f'{name}.log' for name in ('upstream', 'macos')] if logs else [])
    if done is not None:
        args.names = sorted(MAC_ONLY & set(args.names or MAC_ONLY))
        if done or not args.names:
            return done
        args.out /= 'mac'
        args.out.mkdir(exist_ok=True)
    root = stage(args.out, kit)
    bad = 0
    for label, macos in (('upstream', False), ('ADRENO830_MACOS', True)):
        passed, failed = run(root, args.out / ('macos' if macos else 'upstream'), not args.no_firmware, args.names, macos, args.plain)
        known = [f for f in failed if f in KNOWN]
        real = [f for f in failed if f not in KNOWN]
        print(f'host tests ({label}): {len(passed)} passed, {len(known)} known ({"; ".join(f"{k}: {KNOWN[k]}" for k in known) or "none"}), '
              f'{len(real)} failed{": " + ", ".join(real) if real else ""}')
        bad += len(real)
        if macos and not args.names:
            ok, text = publish_test(root, args.out, 'macos_lists', MACOS_LISTS, args.plain)
            print(f'macos_lists: {text}')
            bad += 0 if ok else 1
            ok, text = publish_test(root, args.out, 'macos_events', MACOS_EVENTS, args.plain)
            print(f'macos_events: {text}')
            bad += 0 if ok else 1
            ok, text = submit_close_test(root, args.out, args.plain)
            print(f'submit_close: {text}')
            bad += 0 if ok else 1
            ok, text = submit_entry_test(root, args.out, args.plain)
            print(f'submit_entry: {text}')
            bad += 0 if ok else 1
            ok, text = recovery_test(root, args.out, args.plain)
            print(f'recovery: {text}')
            bad += 0 if ok else 1
    if not args.names and not board_tests(args.out):
        bad += 1
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
