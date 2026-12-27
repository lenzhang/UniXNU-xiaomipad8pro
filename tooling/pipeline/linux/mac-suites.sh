#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# The Mac's half of the kexts' host tests: the suites that skip a part on Linux because it needs Apple's frameworks or runs a
# driver's AArch64 instructions, and all of the GPU driver's. The driver's firmware comes from PIANO_GPU_FW, as for its kext.
# test-linux.py checks that every such suite the kext builders run is here.
set -euo pipefail
cd "$(dirname "$0")/../../.."
suites=(
  package/PianoPower/tests/run-battery-health-host.sh
  package/PianoVideo/tests/run-serializer-host.sh
  package/PianoAudio/tests/run-audio-host.sh
  package/PianoAne/tests/run-ane-host.sh
  package/PianoIR/tests/run-driver-host.sh
  package/PianoThermal/tests/run-driver-host.sh
  package/AppleKeyStoreState/tests/run-host.sh
)
logs=$(mktemp -d "${TMPDIR:-/tmp}/mac-suites.XXXXXX")
trap 'rm -r -- "$logs"' EXIT
jobs=()
for i in "${!suites[@]}"; do
  bash "${suites[i]}" > "$logs/$i" 2>&1 & jobs+=($!)
done
suites+=(tooling/k27/run-a830-host-tests.py)
{ python3 -B tooling/k27/stage-piano-gpu-firmware.py && python3 -B tooling/k27/run-a830-host-tests.py --out "$logs/a830"; } > "$logs/$((${#suites[@]} - 1))" 2>&1 & jobs+=($!)
failed=0
for i in "${!suites[@]}"; do
  if wait "${jobs[i]}"; then tail -n 20 "$logs/$i"; else failed=1; echo "FAILED ${suites[i]}"; cat "$logs/$i"; fi
done
exit "$failed"
