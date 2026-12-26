# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run decay_host.cpp on Piano, or on an exported reference with --reference DIR.

Export Governor.h, SchedulerCallbacks.inc and Scmi.h from drivers/soc/thermal.
Use the same scheduler doubles as schedutil_host.cpp, including for a pre-fix
--thermal DIR. Keep the channel paused so each run sees the same clock scale.
"""
import argparse
from pathlib import Path
import subprocess
import tempfile

tests = Path(__file__).resolve().parent
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--thermal', type=Path, default=tests.parent)
parser.add_argument('--reference', type=Path)
args = parser.parse_args()
host = (args.thermal / 'tests/schedutil_host.cpp').read_text()
if 'scheduling_latency_at_same_basepri' not in host:
    host = host.replace('void *perfctl_state;', 'void *perfctl_state; uint64_t scheduling_latency_at_same_basepri = 0;')

piano = host[:host.index('void testProjection()')] + r"""
using namespace schedutil;
void prepare()
{
  setup();
  gSchedutil = 0;
  for (auto &ds : scheduler.domains) ds.current = 3;
}
uint32_t request(unsigned cpu, uint64_t stamp, uint32_t cur, uint32_t top)
{
  return scheduler.cores[cpu].demandKhz(stamp, halfLife, cur, top);
}
"""

reference = '#include "Governor.h"\n' + host[host.index('#include <atomic>'):host.index('PerfMaxLease gPerfMax;')].replace(
    'using namespace pianothermal;', 'using namespace sm8750thermal; using namespace sm8750thermal::governor;') + r"""
constexpr unsigned SM8750_BANDWIDTH_CPU0 = 0;
void sm8750_bandwidth(unsigned, unsigned, unsigned) {}
int cpuMode = 0;
uint64_t nowUs;
uint64_t mach_absolute_time() { return nowUs; }
#include "SchedulerCallbacks.inc"
constexpr uint64_t halfLife = 32000;
perfcontrol_thread_data idle{PERFCONTROL_CLASS_IDLE, nullptr};
void prepare()
{
  tracker.halfLife = halfLife;
  tracker.base = 100;
  registerPerfcontrol();
  CHECK(installed && stateSize == sizeof(ThreadLoad));
}
uint32_t request(unsigned cpu, uint64_t stamp, uint32_t cur, uint32_t top)
{
  return tracker.liveKhz(cpu, stamp, cur, top);
}
""" + host[host.index('void switchAt('):host.index('void testProjection()')]

with tempfile.TemporaryDirectory(prefix='decay-') as tmp:
    work = Path(tmp)
    if args.reference:
        # The only board constant Scmi.h needs, from Piano's Scmi.h.
        (work / 'ErhaiThermalBoard.h').write_text(
            'namespace sm8750thermal::scmi { constexpr unsigned kShmemBytes = 0x200; }\n')
    (work / 'fixture.h').write_text((reference if args.reference else piano) + '}\n')
    subprocess.run(['clang++', '-std=c++20', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-pthread',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-I', work,
                    '-I', args.reference or args.thermal, '-I', args.thermal / 'tests',
                    tests / 'decay_host.cpp', '-o', work / 'decay'], check=True)
    raise SystemExit(subprocess.run([work / 'decay']).returncode)
