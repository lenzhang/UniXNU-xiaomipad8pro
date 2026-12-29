#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the native ArmCpu patch plan with the pinned source and kernel recipes.

Set ARMCPU_SOURCE to a local ArmCpu Git mirror and K27_RECIPE_DIR to native
kernel compiler recipes. ARMCPU_PORT_REPO selects a different Piano revision.
"""
import importlib
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest

REPO = Path(os.environ.get('ARMCPU_PORT_REPO', Path(__file__).resolve().parents[2])).resolve()
sys.path.insert(0, str(REPO / 'tooling/kernel'))
driver = importlib.import_module('build-kernel')


class ArmCpuHostTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        scratch = TemporaryDirectory(prefix='armcpu-host-')
        cls.addClassCleanup(scratch.cleanup)
        cls.root = Path(scratch.name)
        pins = driver.inputs.source_pins()
        mirror = cls.root / 'mirror'
        mirror.mkdir()
        (mirror / 'ArmCpu').symlink_to(Path(os.environ['ARMCPU_SOURCE']).resolve())
        cls.checkout = cls.root / 'ArmCpu'
        driver.materialize_pin(cls.checkout, 'ArmCpu', pins, mirror)
        for entry in driver.source.patch_plan(None, 'k273', 'native-options', 66):
            if entry['path'].startswith('armcpu/'):
                if entry['path'] == 'armcpu/0011-spi-storm-guard.patch':
                    cls.unguarded = (cls.checkout / 'ArmCpu.cpp').read_text()
                patch = driver.source.verified_patch(entry, None, None)
                subprocess.run([*driver.source.GIT, '-C', cls.checkout, 'apply', '--index', '-'],
                               input=patch, env=driver.source.GIT_ENV, check=True)
        cls.text = (cls.checkout / 'ArmCpu.cpp').read_text()

    def test_darwin_instruction_order(self):
        obj = self.root / 'asm-objects'
        subprocess.run([sys.executable, REPO / 'tooling/k27/build-native-kext.py',
                        'ArmCpu', self.checkout / 'ArmCpu.cpp', '--out', obj], check=True)
        assembly = subprocess.check_output(['xcrun', 'otool', '-tv', obj / 'ArmCpu.o'], text=True).lower()
        instructions = '\n'.join(re.sub(r'^\s*[0-9a-f]+\s+', '', line).replace('\t', ' ')
                                 for line in assembly.splitlines())
        self.assertRegex(instructions, r'isb\nmrs x[0-9]+, cntvct_el0')
        self.assertRegex(instructions, r'msr icc_igrpen1_el1, x[0-9]+\ndsb sy\nisb')
        self.assertRegex(instructions, r'dsb ishst\nmsr icc_sgi1r_el1, x[0-9]+\nisb')
        self.assertRegex(instructions, r'msr cntv_ctl_el0, x[0-9]+\nisb')
        self.assertNotRegex(self.text, r'__asm__ volatile \("[^"]*;')
        self.assertIn(r'msr icc_sgi1r_el1, %1\n\tisb\n\tmrs %0, cntvct_el0', self.text)


    def test_idle_latency_registration(self):
        self.assertEqual(self.text.count('info.powergate_latency = gIdleLatencyNs;'), 2)
        self.assertEqual(self.text.count('setProperty ("ArmCpuIdleLatencyUS",'), 2)
        registration = self.text.index('PE_parse_boot_argn ("armcpu-idle-latency-us"')
        self.assertLess(registration, self.text.index('!prepareGic ()', registration))
        policy = re.search(r'static constexpr uint32_t idleLatencyNs .*?^}', self.text,
                           re.MULTILINE | re.DOTALL).group()
        fixture = self.root / 'latency.cpp'
        fixture.write_text('#include <cstdint>\n' + policy + """
static_assert(idleLatencyNs(0) == 0);
static_assert(idleLatencyNs(1) == 1000);
static_assert(idleLatencyNs(129) == 129000);
static_assert(idleLatencyNs(130) == 130000);
static_assert(idleLatencyNs(5000) == 5000000);
static_assert(idleLatencyNs(5001) == 0);
static_assert(idleLatencyNs(UINT64_MAX) == 0);
""")
        subprocess.run(['c++', '-std=c++20', '-Wall', '-Wextra', '-Werror', '-fsyntax-only', fixture],
                       check=True)
        paths = [entry['path'] for entry in driver.source.patch_plan(None, 'k273', 'native', 66)]
        native = 'k27/0102-k27-armcpu-idle-latency.patch'
        self.assertIn(native, paths)
        patch = (REPO / 'patches' / native).read_text()
        self.assertIn('if (idle_wfe_poll || cpu_data_ptr->cpu_idle_latency != 0)', patch)
        self.assertIn('&virt_idle_exit[2]', patch)


    def test_timer_priority_affects_only_the_virtual_ppi(self):
        self.assertIn('gRaiseTimerPriority = timerPriority == 1;', self.text)
        self.assertIn('write32 (sgi, offset, redistributorPriority (offset, gRaiseTimerPriority))',
                      self.text)
        self.assertIn('read32 (redist + 0x10000, kTimerPriorityWord)', self.text)
        self.assertIn('if ((id & 0xffffff) == 27)', self.text)
        policy = re.search(r'static constexpr uint32_t kVirtualTimerIntid .*?^}\n',
                           self.text, re.MULTILINE | re.DOTALL).group()
        fixture = self.root / 'priority.cpp'
        fixture.write_text('#include <cstdint>\n' + policy + """
static_assert(kVirtualTimerIntid == 16 + 11);
static_assert(kSgiPpiEnable == 0x0800ffff);
static_assert(kTimerPriorityWord == 0x418 && kTimerPriorityShift == 24);
static_assert(redistributorPriority(0x418, false) == 0x80808080);
static_assert(redistributorPriority(0x418, true) == 0x60808080);
constexpr bool otherWordsUnchanged() {
  for (unsigned offset = 0x400; offset < 0x420; offset += 4) {
    if (offset != 0x418 && redistributorPriority(offset, true) != 0x80808080)
      return false;
  }
  return true;
}
static_assert(otherWordsUnchanged());
""")
        subprocess.run(['c++', '-std=c++20', '-Wall', '-Wextra', '-Werror', '-fsyntax-only', fixture],
                       check=True)


    def test_concurrent_ipi_totals(self):
        increments = re.findall(r'__atomic_fetch_add \(&armcpu_ipi_\w+, 1, __ATOMIC_RELAXED\);',
                                self.text)
        self.assertEqual(sum('armcpu_ipi_sent' in line for line in increments), 1)
        self.assertEqual(sum('armcpu_ipi_interrupts' in line for line in increments), 2)
        fixture = self.root / 'ipi.cpp'
        fixture.write_text("""
#include <cassert>
#include <cstdint>
#include <thread>
volatile uint64_t armcpu_ipi_sent = 0, armcpu_ipi_interrupts = 0;
int main() {
  constexpr unsigned iterations = 50000;
  std::thread cores[8];
  for (auto &core : cores) {
    core = std::thread([] {
      for (unsigned i = 0; i < iterations; ++i) {
""" + '\n'.join(increments) + """
      }
    });
  }
  for (auto &core : cores) core.join();
  assert(armcpu_ipi_sent == 8 * iterations);
  assert(armcpu_ipi_interrupts == 16 * iterations);
}
""")
        binary = self.root / 'ipi'
        subprocess.run(['c++', '-std=c++20', '-Wall', '-Wextra', '-Werror', '-pthread',
                        fixture, '-o', binary], check=True)
        subprocess.run([binary], check=True)


    def test_timer_lateness_deadline_bins_and_snapshot(self):
        self.assertEqual(self.text.count('info.processor_idle = &ArmCpu::idleNotify;'), 2)
        self.assertIn('stats.pendingAtIdleExit = false;', self.text)
        self.assertIn('timerLateTicks (mach_absolute_time (), deadline)', self.text)
        self.assertIn('timerStats == 1 && armcpu_timer_deadline != nullptr', self.text)
        start = self.text.index('recordTimerInterrupt (gTimerStats[logicalId')
        self.assertLess(start, self.text.index('rtclock_intr (0);', start))
        policy = re.search(r'struct alignas \(128\) ArmCpuTimerStats .*?'
                           r'static void recordTimerInterrupt .*?^}', self.text,
                           re.DOTALL | re.MULTILINE).group()
        init = re.search(r'if \(timerStats == 1 && armcpu_timer_deadline != nullptr\) \{.*?^    \}',
                         self.text, re.DOTALL | re.MULTILINE).group()
        formatter = re.search(r'extern "C" size_t armcpu_timer_stats_format .*?^}', self.text,
                              re.DOTALL | re.MULTILINE).group()
        fixture = self.root / 'timer.cpp'
        fixture.write_text("""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#define ARMCPU_SMP_SLOTS 8
static uint64_t gTimerStatsHz = 0;
static uint64_t armcpu_ipi_sent = 40, armcpu_ipi_interrupts = 39;
static volatile uint64_t armcpu_irq_long_drains = 2;
static volatile uint32_t armcpu_irq_drain_most = 4294967295u, armcpu_irq_drain_id = 336;
static volatile uint64_t armcpu_spi_storm_count = 3;
static volatile uint32_t armcpu_spi_storm_id = 332;
static constexpr uint64_t NSEC_PER_SEC = 1000000000;
static uint64_t rate, current;
static uint64_t deadline() { return 70000; }
static uint64_t (*armcpu_timer_deadline)() = deadline;
static uint64_t mach_absolute_time() { return current; }
static void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *ticks) {
  assert(ns == NSEC_PER_SEC);
  *ticks = rate;
}
static void boot(unsigned timerStats) {
""" + init + """
}
""" + policy + '\n' + formatter + """
static_assert(timerLateTicks(500, 0) == 0);
static_assert(timerLateTicks(500, 501) == 0);
static_assert(timerLateTicks(500, 500) == 0);
static_assert(timerLateTicks(501, 500) == 1);
static_assert(timerLateTicks(0x100001000ULL, 500) == UINT32_MAX);
static_assert(timerLateBucket(959, 19200000) == 0);
static_assert(timerLateBucket(960, 19200000) == 1);
static_assert(timerLateBucket(3839, 19200000) == 1);
static_assert(timerLateBucket(3840, 19200000) == 2);
static_assert(timerLateBucket(19199, 19200000) == 2);
static_assert(timerLateBucket(19200, 19200000) == 3);
static_assert(timerLateBucket(960, 19200001) == 0);
int main() {
  char buffer[2048];
  assert(armcpu_timer_stats_format(buffer, sizeof buffer) == 0);
  rate = 24000000;
  boot(0);
  assert(gTimerStatsHz == 0);
  armcpu_timer_deadline = nullptr;
  boot(1);
  assert(gTimerStatsHz == 0);
  armcpu_timer_deadline = deadline;
  for (uint64_t hz : {24000000, 19200000}) {
    rate = hz;
    boot(1);
    assert(gTimerStatsHz == hz);
    gTimerStats[0] = {};
    for (unsigned us : {50, 200, 1000}) {
      current = deadline() + hz * us / 1000000 - 1;
      recordTimerInterrupt(gTimerStats[0], false);
      ++current;
      recordTimerInterrupt(gTimerStats[0], false);
    }
    armcpu_timer_stats_format(buffer, sizeof buffer);
    assert(strstr(buffer, "cpu0 awake 1/2/2/1 max_us=1000\\n"));
  }
  gTimerStats[0] = {};
  gTimerStats[7].count[1][3] = 5;
  gTimerStats[7].most[1] = 38400;
  assert(armcpu_timer_stats_format(nullptr, 0) == 0);
  const size_t used = armcpu_timer_stats_format(buffer, sizeof buffer);
  assert(used == strlen(buffer));
  assert(strstr(buffer, "hz=19200000 ipi_sent=40 ipi_taken=39\\n"));
  assert(strstr(buffer, "cpu0 awake 0/0/0/0 max_us=0\\n"));
  assert(strstr(buffer, "cpu7 idle 0/0/0/5 max_us=2000\\n"));
  assert(!strcmp(strstr(buffer, "drains "), "drains long=2 most=4294967295 id=336 storms=3 line=332\\n"));   // last, so older readers keep theirs
  assert(armcpu_timer_stats_format(buffer, 1) == 0 && buffer[0] == '\\0');
  assert(armcpu_timer_stats_format(buffer, 4) == 3 && strcmp(buffer, "hz=") == 0);
}
""")
        binary = self.root / 'timer'
        subprocess.run(['c++', '-std=c++20', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all', fixture,
                        '-o', binary], check=True)
        subprocess.run([binary], check=True)
        patch = REPO / 'patches/k27/0103-k27-armcpu-timer-stats.patch'
        kernel_patch = patch.read_text()
        self.assertIn('SYSCTL_PROC(_machdep, OID_AUTO, armcpu_timer_stats,', kernel_patch)
        self.assertIn('return getCpuDatap()->rtcPop;', kernel_patch)


    def test_longest_drain_names_its_last_interrupt(self):
        """ArmCpu::interrupt itself, its three system register instructions replaced by a scripted controller."""
        body = re.search(r'^void ArmCpu::interrupt \(void\)\n.*?^}', self.text, re.DOTALL | re.MULTILINE).group()
        for instruction, double in (('__asm__ volatile ("mrs %0, icc_iar1_el1" : "=r" (id));', 'id = next ();'),
                                    ('__asm__ volatile ("msr icc_eoir1_el1, %0\\n\\tisb" :: "r" (id) : "memory");',
                                     'assert (id < 1020);')):
            self.assertEqual(body.count(instruction), 1)
            body = body.replace(instruction, double)
        record = re.findall(r'^volatile uint\d+_t armcpu_irq_(?:long_drains|drain_most|drain_id) = \d+;', self.text, re.MULTILINE)
        self.assertEqual(len(record), 3)
        fixture = self.root / 'drain.cpp'
        fixture.write_text("""
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <vector>
#define ARMCPU_SMP_SLOTS 8
#define panic(...) abort()
""" + '\n'.join(record) + """
static uint64_t gTimerStatsHz, armcpu_timer_interrupts, armcpu_ipi_interrupts, armcpu_spi_unhandled, armcpu_core_spi[8], armcpu_core_empty[8];
static uint32_t armcpu_irq_phase, armcpu_irq_id, armcpu_core_timer[8], armcpu_core_sgi[8], armcpu_spi_unhandled_id, gDist = 1;
static bool diagnosePower, gSpiIpi;
static constexpr uint32_t kIpiSpiBase = 1008;
static struct ArmCpuTimerStats { bool pendingAtIdleExit; } gTimerStats[8];
static void recordTimerInterrupt(ArmCpuTimerStats &, bool) {}
static void rtclock_intr(int) {}
static void (*ipi_handler)();
static void write32(uint32_t, uint32_t, uint32_t) {}
static std::vector<uint32_t> script;
static size_t at;
static uint64_t next() { return at < script.size() ? script[at++] : 1023; }
static bool spiDispatch(uint32_t) { return true; }
struct ArmCpu { unsigned logicalId = 0; void interrupt(); };
""" + body + """
static void drain(std::vector<uint32_t> ids) { script = ids; at = 0; ArmCpu().interrupt(); }
int main() {
  drain({});
  assert(armcpu_irq_drain_most == 0 && armcpu_irq_drain_id == 1023 && armcpu_irq_long_drains == 0);
  drain({27, 0, 332});
  assert(armcpu_irq_drain_most == 3 && armcpu_irq_drain_id == 332);
  drain({27, 0});                                    // shorter: the record stays
  drain({115, 115, 27});                             // as long: the first one stays
  assert(armcpu_irq_drain_most == 3 && armcpu_irq_drain_id == 332);
  std::vector<uint32_t> held(500, 336);
  held.insert(held.begin(), 27);
  drain(held);
  assert(armcpu_irq_drain_most == 501 && armcpu_irq_drain_id == 336 && armcpu_irq_long_drains == 1);
}
""")
        binary = self.root / 'drain'
        subprocess.run(['c++', '-std=c++20', '-Wall', '-Wextra', '-Werror', fixture, '-o', binary], check=True)
        subprocess.run([binary], check=True)


    # ------------------------------------------------------------------------------------------------- the storm guard (0011)
    def interrupt_body(self, text):
        """ArmCpu::interrupt with its system register instructions replaced by the model's."""
        body = re.search(r'^void ArmCpu::interrupt \(void\)\n.*?^}', text, re.DOTALL | re.MULTILINE).group()
        for instruction, double in (('__asm__ volatile ("mrs %0, icc_iar1_el1" : "=r" (id));', 'id = acknowledge ();'),
                                    ('__asm__ volatile ("msr icc_eoir1_el1, %0\\n\\tisb" :: "r" (id) : "memory");',
                                     'endOfInterrupt (static_cast<uint32_t> (id));')):
            self.assertEqual(body.count(instruction), 1)
            body = body.replace(instruction, double)
        return body

    def run_storm(self, name, text, main):
        lines = re.search(r'^extern "C" size_t armcpu_irq_lines_format .*?^}', text, re.DOTALL | re.MULTILINE)
        spi = re.search(r'^#define ARMCPU_SPI_SLOTS \d+\n.*?^static bool spiDispatch .*?^}', text, re.DOTALL | re.MULTILINE).group()
        owners = re.search(r'^// Readback after configuration.*?^extern "C" uint64_t armcpu_spi_count .*?^}', text,
                           re.DOTALL | re.MULTILINE).group()
        code = (spi + '\n' + owners).replace('__asm__ volatile ("dsb sy" ::: "memory");',
                                            'std::atomic_thread_fence (std::memory_order_seq_cst);')
        code = code.replace('*reinterpret_cast<volatile uint8_t *> (gDist + 0x400 + intid)', 'gPriority[intid]')
        code = code.replace('reinterpret_cast<volatile uint64_t *> (gDist + 0x6000 + 8 * intid)', '&gRoute[intid]')
        fixture = self.root / f'{name}.cpp'
        guard = '#define ARMCPU_STORM_GUARD 1\n' if 'struct ArmCpuSpiGuard' in text else ''
        fixture.write_text(guard + '#include "armcpu-storm-model.h"\n' + code + '\n' + self.interrupt_body(text) + '\n' + (lines.group() if lines else '') + '\n#include "armcpu-storm-world.h"\n' + main)
        binary = self.root / name
        subprocess.run(['c++', '-std=c++20', '-O1', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-Wno-unused-variable',
                        '-pthread', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-I', REPO / 'tooling/k27', fixture, '-o', binary], check=True)
        subprocess.run([binary], check=True, timeout=60)

    def test_storm_without_the_guard_holds_the_core(self):
        """The series up to 0010: the measured storm (every interrupt its own entry) never ends and leaves the thread nothing."""
        self.run_storm('unguarded', self.unguarded, """
int main() {
  World w;
  attach(336, stuck);
  w.run(now + ms(5));
  assert(w.entries == 0 && w.progress > 0);
  level[336] = true;
  const uint64_t progress = w.progress, from = now;
  w.run(from + ms(2000));
  assert(enabled(336) && w.progress == progress);         // two seconds, no step of the thread
  assert(w.entries > 400000 && w.longestDrain == 1);      // one interrupt per entry: a limit inside one drain sees nothing
}
""")

    def test_storm_guard_ends_a_storm_and_lets_the_line_back_in(self):
        self.run_storm('guarded', self.text, """
int main() {
  for (unsigned perSecond : {175000, 200000, 229000, 340000}) {   // the storm of 2026-12-26: median 229,000 a second
    World w;
    reset();
    attach(336, stuck);
    entryTicks = kHz / perSecond;
    w.run(now + ms(5));
    level[336] = true;
    const uint64_t from = now;
    while (enabled(336)) w.step();
    assert(now - from < ms(10));                          // the longest the core is held
    assert(w.longestDrain == 1 && armcpu_spi_storm_count == 1 && armcpu_spi_storm_id == 336);
    uint64_t begin = now, pause[12];
    for (unsigned n = 0; n < 12; ++n) {                   // 10 ms, then twice as long each time, at most 1.28 s
      const uint64_t progress = w.progress;
      while (!enabled(336)) w.step();
      pause[n] = now - begin;
      const uint64_t want = ms(10u << (n < 7 ? n : 7));
      assert(pause[n] >= want && pause[n] < want + ms(1));
      assert(w.progress - progress > pause[n] / 2);       // the thread runs in the pause
      while (enabled(336)) w.step();
      begin = now;
    }
    assert(armcpu_spi_storm_count == 13 && logged == 1);   // one line in the console, all storms counted
    // In the long run the line costs the core under one per cent.
    const uint64_t held = w.held, start = now;
    w.run(start + ms(20000));
    assert((w.held - held) * 100 < now - start);
    // The device drops its line: the driver has its interrupt back, and after 10 s of quiet the next pause is 10 ms again.
    level[336] = false;
    w.run(now + ms(1300));
    assert(enabled(336));
    w.run(now + ms(10000));
    level[336] = true;
    while (enabled(336)) w.step();
    begin = now;
    while (!enabled(336)) w.step();
    assert(now - begin < ms(11) && logged == 1);
  }
}
""")

    def test_storm_guard_leaves_normal_interrupts_alone(self):
        """The largest rates of this board: UFS 4K random reads at depth 32 (104,345 a second measured, one interrupt each; 148,000
        if a third of them found nothing, as at depth 8), in bursts of a full queue; USB at one interrupt per microframe; Wi-Fi."""
        self.run_storm('normal', self.text, """
int main() {
  for (unsigned rate : {104345, 148000}) {
    for (unsigned burst : {1, 32}) {
      World w;
      reset();
      attach(265, served);
      attach(165, served);
      attach(400, served);
      entryTicks = kHz / 340000;                           // the entry itself as fast as in the storm
      w.source(265, rate / burst, burst);
      w.source(165, 8000, 1);
      w.source(400, 1250, 16);
      w.run(now + ms(3000));
      assert(armcpu_spi_storm_count == 0 && logged == 0);
      assert(armcpu_spi_count(265) > 2ull * rate);
      assert(enabled(265) && enabled(165) && enabled(400));
    }
  }
  // One line at the storm's speed for a full queue and more, then quiet: a burst, not a storm.
  World w;
  reset();
  attach(265, stuck);
  entryTicks = kHz / 340000;
  for (unsigned n = 0; n < 200; ++n) {
    level[265] = true;
    for (unsigned i = 0; i < 1000; ++i) w.step();
    level[265] = false;
    w.run(now + ms(7));
  }
  assert(armcpu_spi_storm_count == 0 && enabled(265));
}
""")

    def test_storm_guard_and_driver_own_the_enable_bit_apart(self):
        self.run_storm('owners', self.text, """
int main() {
  World w;
  attach(332, stuck);
  level[332] = true;
  while (enabled(332)) w.step();
  // The driver masks its line during the pause (GPU sleep): the end of the pause does not switch it on.
  assert(armcpu_spi_mask(332, true) == kIOReturnSuccess);
  w.run(now + ms(3000));
  assert(!enabled(332) && armcpu_spi_storm_count == 1);
  // The driver's unmask switches it on at once, for the pause is over.
  assert(armcpu_spi_mask(332, false) == kIOReturnSuccess && enabled(332));
  // The driver unmasks during a pause: the line stays off for the rest of it.
  while (enabled(332)) w.step();
  const uint64_t from = now;
  armcpu_spi_mask(332, true);
  armcpu_spi_mask(332, false);
  assert(!enabled(332));
  level[332] = false;
  while (!enabled(332)) w.step();
  assert(now - from >= ms(19) && now - from < ms(21));
  // Attached masked: off until the driver says so, whatever another line's storm does.
  assert(armcpu_spi_attach_masked(336, false, stuck, nullptr, nullptr, nullptr) == kIOReturnSuccess);
  level[336] = level[332] = true;
  w.run(now + ms(500));
  assert(!enabled(336) && gSpi[1].count == 0 && armcpu_spi_storm_count > 2);
  // Two storms at once: each has its own pause.
  level[332] = false;
  w.run(now + ms(12000));
  level[332] = true;
  armcpu_spi_mask(336, false);
  w.run(now + ms(300));
  assert(gSpiGuard[0].storms > 2 && gSpiGuard[1].storms > 2 && logged == 2);
  level[332] = level[336] = false;
  w.run(now + ms(1300));
  assert(enabled(332) && enabled(336));
  // A handler that masks its own line.
  attach(210, [](void *) { armcpu_spi_mask(210, true); });
  level[210] = true;
  w.run(now + ms(2000));
  assert(!enabled(210) && armcpu_spi_count(210) == 1);
  assert(armcpu_spi_mask(999, true) == kIOReturnNotFound);
}
""")

    def test_storm_guard_owners_race(self):
        """Driver and guard change the same and neighbouring lines from different cores."""
        self.run_storm('race', self.text, """
int main() {
  attach(336, stuck);
  attach(337, stuck);
  std::atomic<bool> stop{false};
  std::thread guard([&] {
    while (!stop) {
      for (unsigned slot : {0u, 1u}) {
        { SpiOwnerHeld held; spiOwnerChange(slot, kSpiOffGuard, 0); }
        assert(!enabled(336 + slot));                     // nobody but the guard ends the guard's pause
        { SpiOwnerHeld held; spiOwnerChange(slot, 0, kSpiOffGuard); }
      }
    }
  });
  std::thread other([&] { for (unsigned n = 0; n < 200000; ++n) armcpu_spi_mask(337, n & 1); });
  for (unsigned n = 0; n < 200000; ++n) {
    armcpu_spi_mask(336, true);
    assert(!enabled(336));                                // once masked by its driver, off until its driver says so
    armcpu_spi_mask(336, false);
  }
  other.join();
  stop = true;
  guard.join();
  armcpu_spi_mask(337, false);
  assert(enabled(336) && enabled(337) && gSpiGuard[0].off == 0);
}
""")

    def test_storm_the_mask_cannot_end_is_counted(self):
        """No panic: a controller that ignores the mask, and a timer interrupt that never stops."""
        self.run_storm('deaf', self.text, """
int main() {
  World w;
  attach(336, stuck);
  level[336] = true;
  deafController = true;
  w.run(now + ms(200));
  assert(armcpu_spi_storm_count >= 1 && armcpu_spi_storm_count <= 5 && gSpiGuard[0].deaf > 20 && logged == 1);
  deafController = false;
  level[336] = false;
  level[27] = true;
  const uint64_t storms = armcpu_spi_storm_count;
  w.run(now + ms(200));                                   // the timer's own interrupt is not the guard's
  assert(armcpu_spi_storm_count == storms && armcpu_timer_interrupts > 1000);
}
""")

    def test_irq_lines_name_the_storm(self):
        """machdep.armcpu_irq_lines (0012): one read names the line; the text fits the sysctl's 4096 bytes with every slot used
        and every count that the tablet can reach (0013): 2^48 interrupts take 53 years at the 167,000 a second of a storm, and 2^32
        storms over a year, as each ends in a pause of 10 ms or more."""
        self.run_storm('lines', self.text, """
static bool has(const char *text, const char *line) { return strstr(text, line) != nullptr; }
int main() {
  static char text[4096];
  World w;
  attach(265, served);
  attach(336, stuck);
  assert(armcpu_spi_attach_masked(332, false, stuck, nullptr, nullptr, nullptr) == kIOReturnSuccess);
  assert(armcpu_spi_share(265, stuck, nullptr) == kIOReturnSuccess);   // a second handler has no line of its own
  w.source(265, 1000, 1);
  w.run(now + ms(100));
  level[336] = true;
  while (enabled(336)) w.step();
  gInterrupts = false;
  ArmCpu().interrupt();                                   // nothing pending: an entry that takes nothing
  gInterrupts = true;
  size_t used = armcpu_irq_lines_format(text, sizeof text);
  assert(used == strlen(text));
  assert(has(text, "irq 336 n=1750 storms=1 deaf=0 next_ms=20 off=guard\\n"));
  assert(has(text, "irq 332 n=0 storms=0 deaf=0 next_ms=10 off=driver\\n"));
  assert(has(text, "irq 265 n=1") && strstr(strstr(text, "irq 265") + 1, "irq 265") == nullptr);
  assert(has(text, " none=1\\n") && has(text, "cpu7 spi=0 timer=0 ipi=0 none=0\\n") && !has(text, "unhandled"));
  // Every slot used, and every counter as far as it gets.
  for (unsigned n = 0; n < 8; ++n) {
    armcpu_core_spi[n] = armcpu_core_empty[n] = 1ull << 48;
    armcpu_core_timer[n] = armcpu_core_sgi[n] = UINT32_MAX;
  }
  while (armcpu_spi_attach(1000 - gSpiUsed, false, stuck, nullptr, nullptr, nullptr) == kIOReturnSuccess) {}
  for (unsigned slot = 0; slot < ARMCPU_SPI_SLOTS; ++slot) {
    gSpi[slot].count = 1ull << 48;
    gSpiGuard[slot].storms = UINT32_MAX;
    gSpiGuard[slot].deaf = UINT32_MAX;
    gSpiGuard[slot].level = kStormDoublings;
    gSpiGuard[slot].off = 3;
  }
  armcpu_spi_unhandled = UINT64_MAX;
  used = armcpu_irq_lines_format(text, sizeof text);
  assert(used == strlen(text) && used < sizeof text - 1 && has(text, "unhandled n=18446744073709551615 id=0\\n"));
  for (size_t size : {0, 1, 7, 100}) {                    // a short buffer is cut, never overrun
    text[size] = 'x';
    used = armcpu_irq_lines_format(text, size);
    assert(used < (size ? size : 1) && text[size] == 'x');
  }
}
""")
        patch = (REPO / 'patches/k27/0178-k27-armcpu-irq-lines.patch').read_text()
        self.assertIn('const size_t size = 4096;', patch)
        self.assertIn('SYSCTL_PROC(_machdep, OID_AUTO, armcpu_irq_lines,', patch)

    def test_stackshot_wait_is_bounded_both_ways(self):
        """k27 0179: 1 s by default. 0 would leave the resume without a limit (XNU's DebuggerXCallReturn)."""
        patch = (REPO / 'patches/k27/0179-k27-piano-debug-ack-one-second.patch').read_text()
        self.assertIn('+MACHINE_TIMEOUT_ALWAYS_ENABLED(debug_ack_timeout, "debug-ack", 24000000, MACHINE_TIMEOUT_UNIT_TIMEBASE);', patch)

if __name__ == '__main__':
    unittest.main()
