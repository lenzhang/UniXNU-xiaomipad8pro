#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Host test of k27 0061/0062's decisions (tooling/k27/piano-pm/piano_pm_policy.h: the idle state choice with its domains and
# latency holds, the PSCI and LLCC verdicts, the wake sources, the Type-C address, the wake calendar) and of 0064's
# (piano_s2idle_policy.h: the LLCC island read only at an ss3 decision, a driver's cancel of the suspend in progress), with and
# without the sanitizers, and the check that patches/k27/0061+0062 and 0064 add those headers byte for byte under osfmk/arm64/.
# k27 0082 (piano_sleep_next_policy.h: machdep.piano_sleep_max_next's one-shot arm, take, clear, drop and bounds, and the
# suspend's limit, piano-sleep-max's as before when nothing is armed) the same way.
# k27 0205-0207 (the APPS RPMh votes and their sleep / wake sets, the PDC, the IPCC doorbell, the RTC alarms) replaced 0086 / 0087:
# tooling/k27/test-piano-suspend.py runs piano_pm.c itself against a model of the tablet.
# k27 0088 (piano_sleep_sched_policy.h: macOS's scheduled wakes as the suspend's timer, their kinds, the stale / used-up rules,
# the battery check, 0062 / 0082's timer unchanged when first or alone) the same way;
# k27 0186 changes 0061's header: the cover wakes also when it closed after the suspend began, and ends the keyboard as a source.
# k27 0204 (piano_llcc_slices.h: the system cache's slices, their order and the windows a guest may touch) the same way.
# k27 0212 (piano_progress_handoff.h: the kernel progress meter latches at the value userland read, so the boot bar cannot
# step back across the kernel -> WindowServer handoff) the same way, under osfmk/console/.
# k27 0140 (piano_cpuidle_gate_policy.h: piano-cpuidle's PSCI states only after the secondary CPUs' bring-up: level 0 until two
# checks after launchd find all CPUs up. At 30 s warn and keep waiting. 0182 and 0183 add the prime and OSI policy.
# k27 0150 (piano_cpuidle_wake_policy.h: CPU_SUSPEND's wake guard: the gate before the SMC, the virtual-timer ceiling, the burst
# hysteresis) the same way, and a check of the patch's kernel code (its mutants: tooling/k27/test-piano-cpuidle-wake.py).
# k27 0162 changes that header (the ceiling arms the virtual timer on every CPU_SUSPEND, the pad2 K-0160 hang) and has its own
# check of the patch (check-cpuidle-ceiling-patch.py; mutants in test-piano-cpuidle-wake.py).
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
T=$(mktemp -d "${TMPDIR:-/tmp}/piano-pm.XXXXXX")
trap 'rm -rf -- "$T"' EXIT
S=$D/tooling/k27/piano-pm
for t in test_piano_pm_policy test_piano_s2idle_policy test_piano_sleep_next_policy \
    test_piano_sleep_sched_policy test_piano_cpuidle_gate_policy test_piano_cpuidle_wake_policy test_piano_cpuidle_prime_policy \
    test_piano_llcc_slices test_piano_progress_handoff; do
  "${CC:-cc}" -std=c11 -Wall -Wextra -Werror -O2 -I "$S" "$S/$t.c" -o "$T/$t"
  "$T/$t"
  "${CC:-cc}" -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -I "$S" \
    "$S/$t.c" -o "$T/${t}_san"
  "$T/${t}_san"
done
# (0062 adds the stray-SPI mask to 0061's header, 0205 the cluster wakers; 0206 and 0207 change 0064's: applied in order)
for pair in 0061,0062:piano_pm_policy.h 0064,0206,0207:piano_s2idle_policy.h 0082,0230:piano_sleep_next_policy.h \
    0088:piano_sleep_sched_policy.h 0140:piano_cpuidle_gate_policy.h 0150,0162:piano_cpuidle_wake_policy.h \
    0182,0183:piano_cpuidle_prime_policy.h 0204:piano_llcc_slices.h; do
  patches=()
  for n in $(echo "${pair%%:*}" | tr , ' '); do patches+=("$D"/patches/k27/"$n"-*.patch); done
  if [ "${pair#*:}" = piano_pm_policy.h ]; then patches+=("$D"/patches/k27/0186-*.patch "$D"/patches/k27/0205-*.patch); fi   # after 0061 and 0062
  python3 "$D/tooling/k27/check-policy-header.py" "osfmk/arm64/${pair#*:}" "$S/${pair#*:}" "${patches[@]}"
done
python3 "$D/tooling/k27/check-policy-header.py" osfmk/console/piano_progress_handoff.h "$S/piano_progress_handoff.h" \
    "$D"/patches/k27/0212-*.patch
python3 -I "$D/tooling/k27/check-cpuidle-gate-patch.py" "$D"/patches/k27/0140-*.patch
python3 -I "$D/tooling/k27/check-cpuidle-wake-patch.py" "$D"/patches/k27/0150-*.patch
python3 -I "$D/tooling/k27/check-cpuidle-ceiling-patch.py" "$D"/patches/k27/0162-*.patch
# --kext: package/include/PianoPowerContract.h compiled as a kext (the k27 objects' recipe, -Werror), and with K27_KERNEL set
# (a 0062 kernel) its imports resolved against that kernel.
if [ "${1:-}" = --kext ]; then
  if ! python3 "$D/tooling/k27/build-native-kext.py" PianoPowerContractCheck "$S/contract_check.cpp" --out "$T/contract-check" \
      > "$T/contract-check.log" 2>&1; then
    cat "$T/contract-check.log" >&2
    exit 1
  fi
  grep -v -e CCC_OVERRIDE -e 'Adding argument' "$T/contract-check.log" || true
  [ -f "$T/contract-check/contract_check.o" ] || { echo "test-piano-pm: PianoPowerContract.h does not compile as a kext" >&2; exit 1; }
  if [ -n "${K27_KERNEL:-}" ]; then
    python3 -c 'import json, sys; print(json.dumps(sys.argv[1:]))' "$T/contract-check/contract_check.o" > "$T/contract-check/objects.json"
    python3 "$D/tooling/k27/check-kext-imports.py" "$T/contract-check/objects.json" "$K27_KERNEL"
  fi
fi
