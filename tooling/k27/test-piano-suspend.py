#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""k27 0205-0209, 0228-0230, 0238 and 0239 on a model of the tablet: osfmk/arm64/piano_pm.c as the series leaves it, compiled as it is and run through
piano_s2idle_enter() (tooling/k27/piano-suspend/suspend_host.c has the model and the scenarios).

  1. every scenario passes on the whole series (0228: cpu0-5 use CPU_SUSPEND in a system sleep, so every source wakes and CX goes
     off), and its own ones with it (`suspend 0228`: all eight CPUs, what bars the system state, a CPU or a sleep that was lost); on
     the series to 0209 and on the one to 0208 without 0196 CX goes off too; the series to 0208 (0196) keeps it up;
  2. those in REGRESSIONS fail on the series up to 0204 (without 0196), with the message named there, and those in
     REGRESSIONS_0228 on the whole series without 0228;
  3. the tests of piano_rpmh.h, piano_pdc.h (this tree's own) and piano_ipcc.h (the donor's) pass (piano-suspend/test_*.c);
  4. every change in MUTANTS (one rule of the kernel taken out, on the whole series) makes its scenario fail.

macOS on Apple silicon: the model answers the kernel's own arm64 loads, stores and SMCs.   test-piano-suspend.py [-v] [PART]
PART: series (1 and 3; before: the older series of 1), old (2) or mutants=I/N (the I-th of N shares of 4), to run them side by side; all of it without one."""
import concurrent.futures
import glob
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
TOP = os.path.dirname(os.path.dirname(HERE))
MODEL = os.path.join(HERE, 'piano-suspend')
SM8750 = os.path.join(TOP, 'package/PianoA830/adreno830/platform/sm8750')
PM = 'osfmk/arm64/piano_pm.c'
GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}
JOBS = 4      # compile jobs; a PART run has one, so four of them side by side keep to it

REGRESSIONS = {     # scenario: what the kernel before 0205 does wrong
    'short-plug': 'woke by power-key',
    'short-plug-at-entry': 'woke by power-key',
    'short-press': 'woke by usb',
    'unplug': 'woke by usb after 15',
    'plug-dsp': 'the doorbell was cleared',
    'lid-late': 'CX was off between them',
    'scheduled': 'CX was off until then',
    'residency': 'both sets, then the PDC lines, then the system state',
    'foreign': 'no storm',
    'soccp': 'SN0 is held for the SoCCP asleep',
    'record': 'the reason',
    'driver-votes': 'the kernel has a transport',
    'cancel': 'the cancel is taken',
}

REGRESSIONS_0228 = {        # and what the one before 0228 does wrong
    'every-cpu': 'each CPU has made its first CPU_SUSPEND before the first sleep',
    'driver-hold': 'CX was off in spite of them',
    'first-again': 'CX was off',
    'lost-sleep': 'the cluster state at most',
    'display': 'machdep.piano_sleep does not say "display!',
    'devices': 'machdep.piano_sleep does not say " ufs!',
    'bluetooth': 'the kernel takes the controller\'s line',      # 0238
    'wake-watch': 'the next wake is watched as well',         # 0239
}

MUTANTS = [         # what is taken out, file, the text, its replacement, the scenario that must fail
    ('the RTC count taken as it came', 'osfmk/arm64/piano_rtc.h', 'if (low >= v[0]) {', 'if (low >= 0) {', 'rtc-carry'),
    ('the charger\'s arrival not latched', PM, 'supply ? 0 : bit, supply ? bit : 0', '0, supply ? bit : 0',
     'short-plug-at-entry'),
    ('a loss of the supply taken at once', PM, 'supply = !plug; ', 'supply = true; ', 'unplug'),
    ('the RTC alarm not armed again after a feed', PM, 'if (!piano_rtc_alarm_next()) {\n\t\t\t\t\tpiano_spmi_wake_disarm(&piano_wake_rtc);        /*',
     'if (false) {\n\t\t\t\t\tpiano_spmi_wake_disarm(&piano_wake_rtc);        /*', 'residency'),
    ('the wake set not written', PM, 'if (!piano_rpmh_write_ctrl_tcs(PIANO_RPMH_WAKE_TCS_BASE + b, &plan.wake[b])) {',
     'if (false) {', 'residency'),
    ('the sets left armed after the wake', PM, 'piano_rpmh_disarm_irqs_off();   /* k27 0205: before anything', '/* before anything', 'short-press'),
    ('a sync write timeout taken as success', PM,
     '\tif (piano_rsc_rd32(off) == val) {\n\t\t\treturn true;\n\t\t}\n\t\t/* Linux drivers/soc/qcom/rpmh-rsc.c write_tcs_reg_sync */\n\t\tdelay(1);\n\t}\n\treturn false;',
     '\tif (piano_rsc_rd32(off) == val) {\n\t\t\treturn true;\n\t\t}\n\t\t/* Linux drivers/soc/qcom/rpmh-rsc.c write_tcs_reg_sync */\n\t\tdelay(1);\n\t}\n\treturn true;',
     'flush-sync'),
    ('the disarm failure not kept', PM, 'piano_rpmh_disarm_failed = !ok;', 'piano_rpmh_disarm_failed = false; (void)ok;', 'disarm-ss3'),
    ('ss3 allowed while the disarm is unconfirmed', PM, 'if (piano_rpmh_disarm_failed && max > 2) {',
     'if (piano_rpmh_disarm_failed && max > 2 && false) {', 'disarm-ss3'),
    ('the late completion not recorded', PM,
     '(void)piano_rpmh_cache_update(&piano_rpmh_cache, PIANO_RPMH_STATE_ACTIVE, addr, data);', '(void)(addr + data);',
     'late-reap'),
    ('the late completion recorded at the proxy floor', PM,
     'p->count != 0u ? p->cmds[c].data :', '', 'proxy-late-kernel'),
    ('a reused TCS mistaken for the retained ICC transfer', PM, 'p->generation++;', 'p->generation = 1u;', 'icc-kernel-reuse'),
    ('the direct ICC reaper told to replay superseded words', PM, '*live = 0u;', '*live = UINT32_MAX;', 'icc-explicit-wake'),
    ('a later WAKE ignored at late completion', PM, 'state == PIANO_RPMH_STATE_WAKE) {',
     'false) {', 'late-explicit-wake'),
    ('the late completion IRQ not drained', PM, 'piano_rsc_wr32(irq_clr_off, bit);', '(void)irq_clr_off;', 'late-irq'),
    ('an active TCS checked for STATUS and CMD_ENABLE only', PM,
     '\tif (!piano_rpmh_active_tcs_idle_irqs_off()) {\n\t\tpiano_rpmh_flush_busy++;',
     '\tif ((piano_rsc_rd32(piano_tcs_off(0u, PIANO_RSC_TCS_STATUS)) & 1u) == 0u ||\n\t    piano_rsc_rd32(piano_tcs_off(0u, PIANO_RSC_TCS_CMD_ENABLE)) != 0u) {\n\t\tpiano_rpmh_flush_busy++;',
     'late-irq'),
    ('an unseeded cache flushed anyway', PM, 'if (!piano_rpmh_seeded) {', 'if (!piano_rpmh_seeded && false) {', 'seed-magic'),
    ('the failed PDC open leaves the RTC alarm on', PM,
     'if (piano_wake_rtc.armed) {\n\t\t\tpiano_rtc_alarm_off();\n\t\t}\n\t\tpiano_spmi_wake_disarm(&piano_wake_pon);',
     'if (false) {\n\t\t\tpiano_rtc_alarm_off();\n\t\t}\n\t\tpiano_spmi_wake_disarm(&piano_wake_pon);', 'pdc-open-fail'),
    ('the cover left on the firmware\'s level bit', PM, 'piano_pdc_set_spi_level(intid, !gpio);', '', 'residency'),
    ('the doorbell not cleared', PM, 'piano_sleep_last_ipcc += piano_ipcc_drain_signals(', 'if (0) (void)piano_ipcc_drain_signals(', 'foreign'),
    ('another PMIC interrupt not masked', PM, 'if ((uint32_t)apid >= piano_spmi_count || (piano_wake_pon.armed && apid == piano_wake_pon.apid)',
     'if (true || (piano_wake_pon.armed && apid == piano_wake_pon.apid)', 'foreign'),
    ('its enable not given back', PM, 'if (piano_spmi_quieted[apid] != 0u) {', 'if (false) {', 'foreign'),
    ('the arbiter\'s empty line never given up', PM, 'if (piano_spmi_empty >= PIANO_SPMI_EMPTY_MAX) {', 'if (false) {', 'empty-line'),
    ('the arbiter\'s interrupt not ended', PM, '__builtin_arm_wsr64(ICC_EOIR1_EL1, PIANO_PDC_SPMI_INTID);', '', 'residency'),
    ('the Bluetooth controller\'s line armed without the driver\'s word', PM, '\tif (piano_bt_asleep) {\n\t\tpiano_gpio_wake_arm(', '\tif (true) {\n\t\tpiano_gpio_wake_arm(',
     'bluetooth-off'),
    ('its edge taken for another\'s', PM, '\t\t\treason = reason != 0 ? reason : PIANO_WAKE_BLUETOOTH;\n\t\t\tbreak;', '\t\t\tif (reason != 0) {\n\t\t\t\tbreak;\n\t\t\t}',
     'bluetooth'),
    ('the last wake\'s watch not ended by the next sleep (0239)', PM, '\t(void)thread_call_cancel_wait(piano_wdt_call);\n', '', 'wake-watch'),
    ('the keyboard\'s edge judged by the pin alone', PM, 'reason = PIANO_WAKE_KEYBOARD;', 'continue;', 'keyboard'),
    ('the keyboard kept under a closed cover', PM, 'if ((b->src & PIANO_SRC_KEYBOARD) != 0u) {\n\t\t\t\treason', 'if (true) {\n\t\t\t\treason',
     'keyboard-closed'),
    ('cpu0-5 left in WFI (0214)', PM, 'pc->disabled[1] = pc->gicr == NULL;', 'pc->disabled[1] = !prime || pc->gicr == NULL;', 'every-cpu'),
    ('cpu0-5 in CPU_SUSPEND while awake', PM, 'pc->sleep_only ? 0 : piano_cpuidle_level()', 'piano_cpuidle_level()', 'awake-wfi'),
    ('the system state with a device still on', PM, 'int may = piano_sleep_votes_level(&v, level);', 'int may = level;', 'devices'),
    ('the same with the display', PM, 'int may = piano_sleep_votes_level(&v, level);', 'int may = level;', 'display'),
    ('the first sleeps of a trial with the system state (0229)', PM, 'if (may > 2 && n <= piano_sleep_shallow) {', 'if (false) {', 'shallow'),
    ('a display nobody can read taken as off', PM, 'if (!seen || (gdsc', 'if ((gdsc', 'display-unread'),
    ('a collapse vote read the wrong way round', 'osfmk/arm64/piano_sleep_votes.h', 'r->off_is_set ? ~word : word', 'word', 'residency'),
    ('a serial engine as a bar', 'osfmk/arm64/piano_sleep_votes.h', '\tPIANO_SLEEP_BARS,\n', '\tPIANO_SLEEP_BARS = 12,\n', 'devices'),
    ('no mark before the first CPU_SUSPENDs', PM, 'mark[7] = PIANO_SLEEP_REC_LAYOUT | PIANO_SLEEP_REC_FIRST;', 'mark[7] = PIANO_SLEEP_REC_LAYOUT;', 'first-lost'),
    ('the mark not looked at', PM, 'if (marked && how != 2) {', 'if (false) {', 'after-first-lost'),
    ('the prime cores in CPU_SUSPEND in the sleeps of a boot after one that lost a CPU', PM, ' || piano_idle_barred || (piano_rehearse_missed >> cpu & 1u) != 0u ||   /*', ' || (piano_rehearse_missed >> cpu & 1u) != 0u ||   /*', 'after-prime-lost'),
    ('the same in their idle loop', PM, ' || piano_idle_barred || (piano_rehearse_missed >> cpu & 1u) != 0u ||   /*', ' || (piano_rehearse_missed >> cpu & 1u) != 0u ||   /*', 'after-prime-lost-idle'),
    ('a boot that lost a CPU left in ABL fastboot', PM, 'why &= 1u;', 'why &= 0xffu;', 'first-lost-prime'),
    ('a CPU\'s first CPU_SUSPEND in a system sleep, as it came too late for its own at boot', PM, 'const bool may = missed == 0 && ', 'const bool may = ', 'late-cpu'),
    ('the same of a CPU without a park thread', PM, 'const bool may = missed == 0 && ', 'const bool may = ', 'threadless-cpu'),
    ('the same of a CPU that was off line', PM, 'const bool may = missed == 0 && ', 'const bool may = ', 'offline-cpu'),
    ('the boot CPU\'s first one in a system sleep', PM, '\t\tpiano_rehearse_here(boot);\n', '', 'every-cpu'),
    ('a driver\'s latency hold obeyed at a CPU\'s first CPU_SUSPEND (the first trial)', PM, 'UINT64_MAX, &param, UINT32_MAX);', 'UINT64_MAX, &param, held);', 'driver-hold'),
    ('the same in a system sleep, the parked CPUs', PM, 'UINT64_MAX, &param, piano_latency_asleep());', 'UINT64_MAX, &param, piano_latency_us);', 'driver-hold'),
    ('the same, the boot CPU', PM, '\t\t    piano_latency_asleep());', '\t\t    piano_latency_us);', 'driver-hold'),
    ('a first CPU_SUSPEND during a secure call', PM, 'if (mine && !secure) {', 'if (mine) {', 'secure-call-stays'),
    ('a secure call waited for without an end', PM, 'if (piano_rehearse_secure_ms >= PIANO_REHEARSE_SECURE_MS) {', 'if (false) {', 'secure-call-stays'),
    ('a secure call that does not wait for the CPU that is in its first one', PM, '\t\tpiano_rehearse_let_out();   /*', '\t\t/*', 'secure-call-begins'),
    ('a sleep in WFI without a word, as a secure call was cut in two', PM, 'piano_sleep_vote_up(&piano_sleep_up, PIANO_SLEEP_UP_SECURE, 0, 0);', '', 'secure-call-asleep'),
    ('16 ms of tries for a CPU that interrupts keep up', PM, '#define PIANO_REHEARSE_TRY_MS           300', '#define PIANO_REHEARSE_TRY_MS           16', 'busy-cpu'),
    ('a try that an interrupt ended at once taken as one', PM, 'slept = in >= ms / 2;', 'slept = true;', 'busy-cpu'),
    ('a prime core\'s first one in a system sleep, as it came to none at boot', PM, ' || (piano_rehearse_missed >> cpu & 1u) != 0u ||   /* k27 0228 */', ' ||', 'busy-cpu-always'),
    ('a sleep that ended for the record before every CPU was back', PM, 'irq, reason, came_back);', 'irq, reason, came_back | 0x08u);', 'stuck-in-park'),
    ('the same while the others are still parked', PM, 'irq, reason, came_back);', 'irq, reason, came_back | 0x08u);', 'every-cpu'),
    ('a sleep that never ended for the record', PM, '\t\tpiano_sleep_record_ended();   /* k27 0228 */\n', '', 'record'),
    ('the mark lost by the next sleep', PM, 'piano_sleep_rec_flags = PIANO_SLEEP_REC_FIRST;   /* every', 'piano_sleep_rec_flags = 0;   /* every', 'after-first-lost'),
    ('the record not given back', PM, '!piano_sleep_record_io(was, true); i++)', 'i < 0; i++)', 'every-cpu'),
    ('a lost sleep forgotten', PM, '\t\tpiano_sleep_lost_ss3 = true;\n', '', 'lost-sleep'),
    ('a sleep not marked as one with the system state', PM, 'loop_level == 3 ? PIANO_SLEEP_REC_SS3 : 0u', '0u', 'every-cpu'),
    ('the first CPU_SUSPEND left to the first sleep', PM, '\t\t\tgot = piano_idle_do(cdp, pc, level, param, piano_counter(), false, true);\n\t\t\t__builtin_arm_wsr64("CNTV_CTL_EL0", ctl);',
     '\t\t\t__builtin_arm_wsr64("CNTV_CTL_EL0", ctl);', 'every-cpu'),
    ('the system state without a flushed set', PM, 'level > 2 && !flushed ? 2 : level', 'level', 'busy-tcs'),
    ('a driver\'s own votes not told', PM, 'PIANO_RPMH_STATE_ACTIVE, cmds[c].addr, cmds[c].data);\n\t}\n}', 'PIANO_RPMH_STATE_ACTIVE, 0, cmds[c].data);\n\t}\n}', 'driver-votes'),
    ('an address in flight written again', 'osfmk/arm64/piano_rpmh.h', 'if (cmds[i].addr == addr && cmds[i].data != data) {', 'if (cmds[i].addr == ~addr && cmds[i].data != data) {', 'driver-votes'),
    ('the owner word waited for with interrupts masked', PM, '\t\tml_set_interrupts_enabled(istate);\n\t\tif (n == 200000u) {', '\t\tif (n == 200000u) {', 'driver-votes'),
    ('a cover that has settled polled on', PM, '(!b->closing || b->cover_closed)', '!b->closing', 'lid-late'),
    ('a timed wake named before the key that came with it', PM, 'reason = piano_wake_poll(b, supply, frq, &now);   /* a source', 'reason = 0;   /* a source',
     'concurrent-plug'),
    ('the supply not looked at when the DSP rings', PM, 'bool usb_ok = supply && (b->src & PIANO_SRC_USB) &&', 'bool usb_ok = supply && false &&', 'plug-dsp'),
    ('0230\'s second look at the clock after the alarm is set', PM, 'if (now_s < t) {', 'if (true) {', 'alarm-late'),
    ('a trial that goes on to the system state after a lost sleep', PM, 'if (piano_sleep_lost_ss3 && piano_sleep_shallow == 0) {', 'if (piano_sleep_lost_ss3) {', 'shallow'),
    ('the votes named as they were asleep', PM, 'piano_sleep_gcc_votes[2], piano_sleep_own_n, piano_sleep_own_votes));',
     'piano_sleep_gcc_votes[2], piano_rpmh_standing(&piano_rpmh_cache, piano_sleep_own_votes, sizeof(piano_sleep_own_votes)), piano_sleep_own_votes));', 'own-side'),
]


def run(*args, **kw):
    return subprocess.run(args, env=GIT_ENV, capture_output=True, text=True, **kw)


def fail(text):
    sys.exit('FAIL ' + text)


def series(tree, last, wfi=False):
    """The kernel's own files as the series to LAST leaves them; the hunks of Apple's files are left out.
    WFI includes 0196 (the first cluster stays in WFI); without it, 0196 is skipped."""
    subprocess.run(['git', 'init', '-q', tree], env=GIT_ENV, check=True)
    held = {line.strip() for line in open(os.path.join(TOP, 'patches/k27/HELD')) if line.strip() and line[0] != '#'}
    patches = []
    for patch in sorted(glob.glob(os.path.join(TOP, 'patches/k27/0*.patch'))):
        name = os.path.basename(patch)
        # Exercise the same proxy aggregation with each post-0205 idle policy, including the pre-0209 variants.
        proxy = last >= 205 and name.endswith('-rpmh-proxy-votes.patch')
        if (int(name[:4]) <= last or proxy) and (wfi or name[:4] != '0196') and name not in held and re.search(r'^\+\+\+ b/osfmk/(arm64|kern)/piano_', open(patch).read(), re.M):
            patches.append(patch)
    r = run('git', '-C', tree, 'apply', '--include=osfmk/arm64/piano_*', '--include=osfmk/kern/piano_*', *patches)
    if r.returncode:
        fail('the series to %04d does not apply: %s' % (last, r.stderr.strip()[:400]))


def build(tree, out, old=False, model=None):
    """MODEL: the object of a build with the same headers, taken as it is."""
    inc = os.path.join(out, 'inc')
    names = set()
    for f in [os.path.join(tree, PM)] + glob.glob(os.path.join(tree, 'osfmk/arm64/piano_*.h')):
        names.update(re.findall(r'^#include <([^>]+)>', open(f).read(), re.M))
    for n in names:                                         # XNU's headers: piano-suspend/kernel_stub.h stands for them
        if re.match(r'(arm64|kern)/piano_|std|string\.h|errno\.h|inttypes\.h|sys/(cdefs|errno)\.h', n):
            continue
        os.makedirs(os.path.dirname(os.path.join(inc, n)), exist_ok=True)
        open(os.path.join(inc, n), 'w').close()
    exe, r = os.path.join(out, 'suspend'), None
    model_o, pm_o = model or os.path.join(out, 'model.o'), os.path.join(out, 'piano_pm.o')
    sources = [(os.path.join(tree, PM), pm_o)]
    if not model:
        sources.append((os.path.join(MODEL, 'suspend_host.c'), model_o))
    # Run the direct writer against the same RSC and kernel as the suspend model.
    direct = [] if old else [os.path.join(os.path.dirname(model_o), 'Sm8750Rpmh.o')]
    if direct and not model:
        sources.append((os.path.join(SM8750, 'Sm8750Rpmh.c'), direct[0]))
    for source, obj in sources:
        r = run('xcrun', 'clang', '-std=gnu17', '-O1', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-Wno-sign-compare',
                '-fno-builtin-printf', *(['-DPIANO_NO_RPMH'] if old else []), '-include', os.path.join(MODEL, 'kernel_stub.h'),
                '-I', inc, '-I', SM8750, '-I', os.path.join(tree, 'osfmk'), '-c', source, '-o', obj)
        if r.returncode:
            return exe, r
    return exe, run('xcrun', 'clang', pm_o, model_o, *direct, '-o', exe)


def scenario(exe, name, *mode):
    r = run(exe, name, *mode)
    return r.returncode == 0, r.stdout + ('' if r.returncode in (0, 1) else 'FAIL %s: ended by %d\n' % (name, r.returncode))


def failures(text):
    return '\n'.join(line for line in text.splitlines() if line.startswith('FAIL '))


def main():
    verbose = '-v' in sys.argv
    part = next((a for a in sys.argv[1:] if a != '-v'), '')
    share = re.fullmatch(r'mutants=([1-9])/([1-9])', part)
    if part not in ('', 'series', 'before', 'old') and not share:
        sys.exit(__doc__)
    if sys.platform != 'darwin' or os.uname().machine != 'arm64':
        sys.exit('test-piano-suspend: needs macOS on Apple silicon')
    with tempfile.TemporaryDirectory(prefix='piano-suspend.') as t, concurrent.futures.ThreadPoolExecutor(1 if part else JOBS) as pool:
        all_trees = {'old': (204, False), 'no0196': (208, False), 'wfi': (208, True), 'gic': (209, True), 'last': (227, True),
                     'whole': (9999, True)}
        use = (['old', 'last'] if part == 'old' else list(all_trees) if not part else
               ['whole'] if share or part == 'series' else ['no0196', 'wfi', 'gic'])
        trees = {k: all_trees[k] for k in use}
        list(pool.map(lambda k: series(os.path.join(t, k), trees[k][0], trees[k][1]), trees))
        exes = {}
        for k in trees:
            exes[k], r = build(os.path.join(t, k), os.path.join(t, k + '-out'), k == 'old')
            if r.returncode:
                fail('%s does not build:\n%s' % (k, r.stderr[:3000]))
        done = []
        if part in ('', 'series'):
            for name in ('test_rpmh', 'test_pdc', 'test_ipcc_s2idle'):
                exe = os.path.join(t, name)
                r = run('cc', '-std=gnu17', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-I', os.path.join(t, 'whole/osfmk/arm64'), os.path.join(MODEL, name + '.c'), '-o', exe)
                r = r if r.returncode else run(exe)
                if r.returncode:
                    fail('%s: %s' % (name, (r.stdout + r.stderr)[-2000:]))
                print(r.stdout.strip().splitlines()[-1])
            names = run(exes['whole']).stdout.split()
            own = run(exes['whole'], '0228').stdout.split()
            results = dict(zip(names + own, pool.map(lambda n: scenario(exes['whole'], n), names + own)))
            for n in names + own:
                if verbose:
                    print(results[n][1])
                if not results[n][0]:
                    fail('on the whole series: ' + failures(results[n][1]))
                print(results[n][1].splitlines()[-1])
            whole_residency = next(x for x in results['residency'][1].splitlines() if x.startswith('residency: '))[11:]
            print('residency:', whole_residency)
            done.append('%d scenarios and 0228\'s %d pass on the whole series (CX off, %s)' % (len(names), len(own),
                                                                                         whole_residency.split(',')[0]))

        if part in ('', 'before'):
            names = run(exes['gic']).stdout.split()
            for tree, mode, what in (('wfi', ('wfi',), 'the series to 0208 (0196: WFI, CX up)'), ('gic', (), 'the series to 0209 (CX off)'),
                                     ('no0196', (), 'the series to 0208 without 0196 (CX off)')):
                for n, (ok, text) in zip(names, pool.map(lambda n: scenario(exes[tree], n, *mode), names)):
                    if verbose:
                        print(text)
                    if not ok:
                        fail('on %s: %s' % (what, failures(text)))
                done.append('%d scenarios pass on %s' % (len(names), what))

        if part in ('', 'old'):
            for n, (ok, text) in zip(REGRESSIONS, pool.map(lambda n: scenario(exes['old'], n), REGRESSIONS)):
                if ok or REGRESSIONS[n] not in failures(text):
                    fail('%s was to fail on the series to 0204 with "%s":\n%s' % (n, REGRESSIONS[n], failures(text) or 'it passed'))
                print('before 0205, %s: %s' % (n, failures(text).splitlines()[0][5:]))
            done.append('%d scenarios fail before 0205' % len(REGRESSIONS))
            for n, (ok, text) in zip(REGRESSIONS_0228, pool.map(lambda n: scenario(exes['last'], n), REGRESSIONS_0228)):
                if ok or REGRESSIONS_0228[n] not in failures(text):
                    fail('%s was to fail on the series without 0228 with "%s":\n%s' % (n, REGRESSIONS_0228[n], failures(text) or 'it passed'))
                print('before 0228, %s: %s' % (n, failures(text).splitlines()[0][5:][:160]))
            done.append('%d scenarios fail before 0228' % len(REGRESSIONS_0228))

        if not part or share:
            mine = range(len(MUTANTS))[int(share[1]) - 1::int(share[2])] if share else range(len(MUTANTS))
            source = {f: open(os.path.join(t, 'whole', f)).read() for f in {m[1] for m in MUTANTS}}

            def mutant(i):
                what, path, text, other, name = MUTANTS[i]
                if source[path].count(text) != 1:
                    return 'mutant "%s": its text is in %s %d times' % (what, path, source[path].count(text)), None
                tree = os.path.join(t, 'm%d' % i)
                run('cp', '-R', os.path.join(t, 'whole'), tree, check=True)
                with open(os.path.join(tree, path), 'w') as f:
                    f.write(source[path].replace(text, other))
                exe, r = build(tree, tree + '-out', model=os.path.join(t, 'whole-out', 'model.o'))
                if r.returncode:
                    return 'mutant "%s" does not build:\n%s' % (what, r.stderr[:2000]), None
                ok, text = scenario(exe, name)
                return ('mutant "%s" passed %s' % (what, name) if ok else None), failures(text)

            for i, (error, text) in zip(mine, pool.map(mutant, mine)):
                if error:
                    fail(error)
                print('without "%s": %s' % (MUTANTS[i][0], text.splitlines()[0][5:] if text else 'no result'))
            done.append('%d mutants caught' % len(mine))
    print('test-piano-suspend: ' + ', '.join(done))


if __name__ == '__main__':
    main()
