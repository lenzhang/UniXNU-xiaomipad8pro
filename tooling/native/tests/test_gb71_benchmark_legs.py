#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the tracked Geekbench runner with fake sysctl and process commands."""

from pathlib import Path
import subprocess
import tempfile
import unittest

RUNNER = Path(__file__).resolve().parents[1] / 'qualify-pad2-s36p13-gb71-sg.sh'
METAL_AB = RUNNER.with_name('qualify-pad2-s36p16-gb71-metal-ab.sh')
FIXTURE = r'''
source "$1"
spool=$2
evidence=$2
scenario=$3
SYSCTL=fake_sysctl
PS=fake_ps
PGREP=fake_pgrep
MDUTIL=fake_mdutil
BENCH_KILL=fake_kill
: > "$spool/writes"
: > "$spool/signals"
printf 'piano-arm-isa: cpu=0 midr=0 isar0=0 isar1=0 isar2=0\npfr0=0 pfr1=0\n' > "$evidence/piano-arm-isa.txt"
for setting in "${CPU_TUNABLES[@]}" "${METAL_TUNABLES[@]}"; do
    printf '7\n' > "$spool/${setting%%=*}"
done
if [[ $scenario != old ]]; then
    printf '7\n' > "$spool/$GPU_IDLE_HOLD"
    if [[ $scenario == active_lease ]]; then
        printf '1\n' > "$spool/$PERF_MAX"
    else
        printf '0\n' > "$spool/$PERF_MAX"
    fi
fi
fake_sysctl() {
    case $1 in
        -n) [[ -f $spool/$2 ]] && cat "$spool/$2" ;;
        -w)
            local key=${2%%=*}
            [[ -f $spool/$key ]] || return 1
            printf '%s\n' "$2" >> "$spool/writes"
            printf '%s\n' "${2#*=}" > "$spool/$key"
            ;;
        *) return 1 ;;
    esac
}
fake_mdutil() {
    local volume=${!#}
    local file="$spool/index${volume//\//_}"
    if [[ $1 == -s ]]; then
        if [[ -f $file ]]; then echo 'Indexing disabled.'; else echo 'Indexing enabled.'; fi
    elif [[ $2 == off ]]; then
        touch "$file"
    else
        rm -f "$file"
    fi
}
fake_pgrep() { printf '%s\n' 21 22 23 24 25 26 27 28 29 30; }
fake_ps() {
    local pid=$2 what=$4
    case $what in
        lstart=)
            if [[ $pid == 24 && -f $spool/reused ]]; then
                echo 'Thu Dec 10 10:05:00 2026'
            else
                echo '  Thu Dec 10 10:00:00 2026'
            fi
            ;;
        comm=)
            local names=(WallpaperAerialsExt VTDecoderXPCService 'Siri AI' Weather replayd WindowServer Weather NotificationCenter mds_stores WallpaperAerialsExtension)
            printf '/System/Library/%s\n' "${names[pid-21]}"
            ;;
        state=)
            if [[ $pid == 27 ]]; then echo ' T'; else echo ' S'; fi
            ;;
        *) return 1 ;;
    esac
}
fake_kill() {
    printf '%s %s\n' "$1" "$2" >> "$spool/signals"
    if [[ $scenario == stopped_abort && $1 == -STOP ]]; then
        kill -TERM "$$"
    fi
}
driver_evidence() { :; }
kernel_evidence() { :; }

expect() {
    local key=${1%%=*}
    [[ $(fake_sysctl -n "$key") == "${1#*=}" ]] || exit 91
}

bench_phase() {
    local setting
    echo "$1" >> "$spool/phases"
    for setting in "${CPU_TUNABLES[@]}"; do expect "$setting"; done
    if [[ $scenario != old ]]; then expect "$PERF_MAX=1"; fi
    [[ $(tail -5 "$spool/signals") == $'-STOP 23\n-STOP 24\n-STOP 25\n-STOP 28\n-STOP 29' ]] || exit 92
    [[ -e $spool/processes.saved && -e $spool/spotlight.saved ]] || exit 93
    if [[ $1 == cpu ]]; then
        for setting in "${METAL_TUNABLES[@]}"; do expect "${setting%%=*}=7"; done
        case $scenario in
            signal) touch "$spool/reused"; kill -TERM "$$" ;;
            abort) exit 17 ;;
            failed_cpu) return 1 ;;
        esac
    else
        for setting in "${METAL_TUNABLES[@]}"; do expect "$setting"; done
        if [[ $scenario != old ]]; then expect "$GPU_IDLE_HOLD=1500"; fi
        if [[ $scenario == metal_signal ]]; then kill -TERM "$$"; fi
    fi
}

trap bench_cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM HUP
case $scenario in
    old|metal|metal_signal|active_lease) run_bench_legs metal 0 ;;
    *) run_bench_legs both 1 ;;
esac
'''


class BenchmarkLegs(unittest.TestCase):
    QUIESCED = [23, 24, 25, 28, 29]

    def run_scenario(self, scenario, status, phases, stopped, resumed):
        with tempfile.TemporaryDirectory(prefix='gb71-legs-') as temp:
            root = Path(temp)
            result = subprocess.run(['/bin/bash', '-c', FIXTURE, 'fixture', str(RUNNER), temp, scenario],
                                    capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, status, result.stdout + result.stderr)
            phase_log = root / 'phases'
            self.assertEqual(phase_log.read_text().splitlines() if phase_log.exists() else [], phases)
            signals = [f'-STOP {pid}' for pid in stopped] + [f'-CONT {pid}' for pid in resumed]
            self.assertEqual((root / 'signals').read_text().splitlines(), signals * max(1, len(phases)))
            restore = (root / 'restore-settings.log').read_text()
            conditions = root / 'bench-conditions.txt'
            for pid in stopped:
                self.assertIn(f'Pausing PID {pid}', conditions.read_text())
            for pid in resumed:
                self.assertIn(f'Resumed PID {pid}', restore)
            self.assertFalse(list(root.glob('*.saved')))
            self.assertFalse(list(root.glob('index*')))
            writes = (root / 'writes').read_text()
            if scenario in ('old', 'stopped_abort', 'active_lease'):
                self.assertNotIn('piano_cpufreq_perf_max', writes)
                if scenario == 'active_lease':
                    self.assertEqual((root / 'machdep.piano_cpufreq_perf_max').read_text(), '1\n')
            else:
                self.assertEqual((root / 'machdep.piano_cpufreq_perf_max').read_text(), '0\n')
            for key in root.glob('machdep.piano_*'):
                if not key.name.endswith('perf_max'):
                    self.assertEqual(key.read_text(), '7\n', key.name)
            if 'metal' not in phases:
                self.assertNotIn('piano_gpu_', writes)
            if scenario == 'signal':
                self.assertIn('Skipped SIGCONT for PID 24', restore)
            if scenario == 'old':
                self.assertIn('Running with the adaptive governor', (root / 'bench-conditions.txt').read_text())

    def test_media_services_stay_runnable_in_all_benchmark_filters(self):
        # During display changes those services must answer asynchronous acquire requests.
        scripts = sorted(RUNNER.parent.glob("qualify-pad2-*-gb71-sg.sh"))
        self.assertIn(RUNNER, scripts)
        for script in scripts:
            with self.subTest(script=script.name):
                filters = [line for line in script.read_text().splitlines() if 'local process=' in line]
                self.assertTrue(filters)
                for line in filters:
                    self.assertNotRegex(line, r'WallpaperAerials|VTDecoder')
        creator = RUNNER.parents[1] / 'benchmarks' / 'qualify-pad2-3d-and-creator-bench.sh'
        for line in creator.read_text().splitlines():
            if 'for spec in' in line:
                self.assertNotRegex(line, r'WallpaperAerials|VTDecoder')

    def test_cpu_then_metal(self):
        self.run_scenario('both', 0, ['cpu', 'metal'], self.QUIESCED, self.QUIESCED)

    def test_older_kc(self):
        self.run_scenario('old', 0, ['metal'], self.QUIESCED, self.QUIESCED)

    def test_metal_only(self):
        self.run_scenario('metal', 0, ['metal'], self.QUIESCED, self.QUIESCED)

    def test_metal_signal_restores_both_settings(self):
        self.run_scenario('metal_signal', 143, ['metal'], self.QUIESCED, self.QUIESCED)

    def test_metal_keeps_existing_perf_max_lease(self):
        self.run_scenario('active_lease', 0, ['metal'], self.QUIESCED, self.QUIESCED)

    def test_sigterm_with_reused_pid(self):
        self.run_scenario('signal', 143, ['cpu'], self.QUIESCED, [23, 25, 28, 29])

    def test_abort(self):
        self.run_scenario('abort', 17, ['cpu'], self.QUIESCED, self.QUIESCED)

    def test_interrupted_while_stopping(self):
        self.run_scenario('stopped_abort', 143, [], [23], [23])

    def test_failed_cpu_still_restores_before_metal(self):
        self.run_scenario('failed_cpu', 1, ['cpu', 'metal'], self.QUIESCED, self.QUIESCED)


class MetalAB(unittest.TestCase):
    def run_pair(self, first_status):
        fixture = r'''
        source "$1"
        evidence=fixture
        bench_phase() {
            printf 'LEG %s %s %s %s %s\n' "$gb71_direct_compute" "$1" "$2" "$3" "$4"
            if [[ $gb71_direct_compute == 0 ]]; then return "$first_status"; fi
        }
        verify_metal_workloads() { printf 'VERIFY %s\n' "$1"; }
        first_status=$2
        run_metal_pair 1
        '''
        result = subprocess.run(['/bin/bash', '-c', fixture, 'fixture', str(METAL_AB), str(first_status)],
                                capture_output=True, text=True, check=False)
        self.assertEqual(result.returncode, first_status, result.stderr)
        self.assertEqual([line for line in result.stdout.splitlines()
                          if line.startswith(('LEG ', 'VERIFY '))], [
            'LEG 0 jump1-turnip 1 --gpu Metal',
            'VERIFY fixture/jump1-turnip.console.txt',
            'LEG 1 jump2-direct 1 --gpu Metal',
            'VERIFY fixture/jump2-direct.console.txt',
        ])

    def test_compares_turnip_then_direct(self):
        self.run_pair(0)

    def test_failed_turnip_keeps_direct_evidence(self):
        self.run_pair(1)


if __name__ == '__main__':
    unittest.main()
