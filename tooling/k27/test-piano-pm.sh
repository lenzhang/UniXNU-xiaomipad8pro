#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Host test of k27 0061/0062's decisions (tooling/k27/piano-pm/piano_pm_policy.h: the idle state choice with its domains and
# latency holds, the PSCI and LLCC verdicts, the wake sources, the Type-C address, the wake calendar) and of 0064's
# (piano_s2idle_policy.h: the LLCC island read only at an ss3 decision, a driver's cancel of the suspend in progress), with and
# without the sanitizers, and the check that patches/k27/0061+0062 and 0064 add those headers byte for byte under osfmk/arm64/.
# k27 0082 (piano_sleep_next_policy.h: machdep.piano_sleep_max_next's one-shot arm, take, clear, drop and bounds, and the
# suspend's limit, piano-sleep-max's as before when nothing is armed) the same way.
# k27 0086 (piano_rpmh_sleep_policy.h: the owner-registered DRV2 sleep / wake table and its order in the two sets, every refusal
# of the gate, the flush on a model of DRV2's registers, ss3 only after a flush, both sets disarmed after the wake) the same way.
# k27 0088 (piano_sleep_sched_policy.h: macOS's scheduled wakes as the suspend's timer, their kinds, the stale / used-up rules,
# the battery check, 0062 / 0082's timer unchanged when first or alone) the same way;
# k27 0186 changes 0061's header: the cover wakes also when it closed after the suspend began, and ends the keyboard as a source.
# k27 0140 (piano_cpuidle_gate_policy.h: piano-cpuidle's PSCI states only after the secondary CPUs' bring-up: level 0 until two
# checks 1 s apart found every CPU up, or 30 s; a sysctl-set level stays) the same way, and a check of the patch's kernel code.
# k27 0087 changes the rpmh header (the wake set's commands ask for a response).
# k27 0150 (piano_cpuidle_wake_policy.h: CPU_SUSPEND's wake guard: the gate before the SMC, the virtual-timer ceiling, the burst
# hysteresis) the same way, and a check of the patch's kernel code (its mutants: tooling/k27/test-piano-cpuidle-wake.py).
# k27 0162 changes that header (the ceiling arms the virtual timer on every CPU_SUSPEND, the pad2 K-0160 hang) and has its own
# check of the patch (check-cpuidle-ceiling-patch.py; mutants in test-piano-cpuidle-wake.py).
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
T=$(mktemp -d "${TMPDIR:-/tmp}/piano-pm.XXXXXX")
trap 'rm -rf -- "$T"' EXIT
S=$D/tooling/k27/piano-pm
for t in test_piano_pm_policy test_piano_s2idle_policy test_piano_sleep_next_policy test_piano_rpmh_sleep_policy \
    test_piano_sleep_sched_policy test_piano_cpuidle_gate_policy test_piano_cpuidle_wake_policy; do
  "${CC:-cc}" -std=c11 -Wall -Wextra -Werror -O2 -I "$S" "$S/$t.c" -o "$T/$t"
  "$T/$t"
  "${CC:-cc}" -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -I "$S" \
    "$S/$t.c" -o "$T/${t}_san"
  "$T/${t}_san"
done
# (0062 adds the stray-SPI mask to 0061's header; 0086 adds piano_rpmh_sleep_policy.h, 0087 changes it: applied in order)
for pair in 0061,0062:piano_pm_policy.h 0064:piano_s2idle_policy.h 0082:piano_sleep_next_policy.h 0086,0087:piano_rpmh_sleep_policy.h \
    0088:piano_sleep_sched_policy.h 0140:piano_cpuidle_gate_policy.h 0150,0162:piano_cpuidle_wake_policy.h; do
  patches=()
  for n in $(echo "${pair%%:*}" | tr , ' '); do patches+=("$D"/patches/k27/"$n"-*.patch); done
  if [ "${pair#*:}" = piano_pm_policy.h ]; then patches+=("$D"/patches/k27/0186-*.patch); fi   # on top of 0061 and 0062
  python3 "$D/tooling/k27/check-policy-header.py" "osfmk/arm64/${pair#*:}" "$S/${pair#*:}" "${patches[@]}"
done
# 0140's kernel code: the level in force starts at the gate's initial level (not the boot argument's), the gate is armed from init,
# its tick raises through the policy header and a sysctl write marks the level as set (fails on the pre-0140 init, which stored
# the argument's level in force at once).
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
