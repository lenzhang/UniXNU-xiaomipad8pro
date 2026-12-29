# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Probe the real callbacks with the same off-CPU gap but different runnable waits.
--proposal builds an isolated host experiment only. No installed sources change.
"""
from pathlib import Path
import subprocess
import sys
import tempfile

thermal = Path(__file__).resolve().parents[3] / 'PianoThermal'
host = (thermal / 'tests/schedutil_host.cpp').read_text()
host = host.replace('void *perfctl_state;', '''void *perfctl_state;
  uint64_t scheduling_latency_at_same_basepri = 0;''')
probe = r'''
int main()
{
  setup();
  constexpr uint32_t high = schedutil::kUtilOne;
  for (unsigned i = 0; i < 4; ++i) {
    const unsigned target = i == 1 ? 6 : 0;
    const uint64_t start = 1000 + 10000 * i;
    ThreadLoad load{start, high / 4, high / 4, high};
    perfcontrol_thread_data task{7, &load};
    switchAt(0, start, task, idle);
    const auto out = load.fiEst;
    task.scheduling_latency_at_same_basepri = i < 2 ? 4000 : i == 2 ? 0 : 500;
    switchAt(target, start + 4000, idle, task);
    std::fprintf(stderr, "cpu 0->%u gap 4000 runnable %llu est %u off %u on %u\n",
                 target, (unsigned long long)task.scheduling_latency_at_same_basepri,
                 high, out, load.fiEst);
    if (out != high || load.fiEst != (i < 2 ? high : high - (high - high / 4) / 4)) ++errors;
    switchAt(target, start + 4100, task, idle);
  }
  return errors != 0;
}
'''
with tempfile.TemporaryDirectory() as tmp:
    work = Path(tmp)
    if '--proposal' in sys.argv:
        inc = (thermal / 'SchedulerCallbacks.inc').read_text()
        inc = inc.replace('ThreadLoad *off, ThreadLoad *on)', 'ThreadLoad *off, ThreadLoad *on, uint64_t wait = 0)')
        inc = inc.replace('off, on, scale);', 'off, on, scale, wait);')
        inc = inc.replace('threadLoad(off), threadLoad(on));',
                          'threadLoad(off), threadLoad(on), on ? on->scheduling_latency_at_same_basepri : 0);')
        (work / 'SchedulerCallbacks.inc').write_text(inc)
        hdr = (thermal / 'Schedutil.h').read_text()
        hdr = hdr.replace('ThreadLoad *on, uint32_t scale)', 'ThreadLoad *on, uint32_t scale, uint64_t wait = 0)')
        hdr = '\n'.join(line for line in hdr.splitlines() if 'else if (off->fiEst - off->fiUtil' not in line)
        hdr = hdr.replace('      const uint64_t sleep = remains(now - on->stamp, halfLife);', '''
      if (now - on->stamp > wait && on->fiEst > on->fiUtil && on->fiEst - on->fiUtil >= kUtilOne / 100)
        on->fiEst -= (on->fiEst - on->fiUtil) >> 2;
      const uint64_t sleep = remains(now - on->stamp, halfLife);''')
        (work / 'Schedutil.h').write_text(hdr)
    (work / 'probe.cpp').write_text(host.replace('int main()', 'void originalTests()') + '\nunsigned errors;\n' + probe)
    subprocess.run(['clang++', '-std=c++20', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-pthread',
                    '-I', thermal, '-I', thermal / 'tests', work / 'probe.cpp', '-o', work / 'probe'], check=True)
    sys.exit(subprocess.run([work / 'probe']).returncode)
