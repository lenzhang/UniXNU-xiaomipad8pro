#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host tests of piano-ux-goals: builds it as for the tablet, then test_ux_goals.py. Usage: tests/run-tests.sh
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
bash "$here/../build.sh" "$out"
codesign -d --entitlements - "$out/uxact" 2>/dev/null | grep -q kTCCServicePostEvent
if codesign -d --entitlements - "$out/uxact-plain" 2>/dev/null | grep -q kTCC; then echo "uxact-plain has an entitlement"; exit 1; fi
# Side by side: each test has a folder of its own.
export PYTHONDONTWRITEBYTECODE=1
tests=(Recorded Rate Animation Delay Wake App Cpu)
while read -r name; do tests+=("Script.$name"); done < <(sed -n '/^class Script/,$ s/^    def \(test_[a-z_0-9]*\).*/\1/p' "$here/test_ux_goals.py")
pids=()
for t in "${tests[@]}"; do python3 "$here/test_ux_goals.py" "$out" "$t" > "$out/$t.log" 2>&1 & pids+=($!); done
fail=0
for i in "${!pids[@]}"; do
  if wait "${pids[$i]}"; then echo "PASS ${tests[$i]} ($(sed -n 's/^Ran \([0-9]*\) .*/\1/p' "$out/${tests[$i]}.log"))"
  else echo "FAIL ${tests[$i]}"; cat "$out/${tests[$i]}.log"; fail=1; fi
done
exit $fail
