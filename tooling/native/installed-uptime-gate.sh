#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Source of the harness copy /tmp/installed-uptime-gate.sh (the release install wrappers from Step 3.6.36 and tabletrun.sh call it).
# installed-uptime-gate.sh SSH-CMD...  e.g.  installed-uptime-gate.sh /tmp/pssh.sh pad1   |   installed-uptime-gate.sh /tmp/tssh
# Harness rule 2026-12-15 (kernel lane experiment E, private/host-checks/20261214-kernel-cpuperf): a RAM boot started 8-15 s
# after the installed system came up fails, even with the installed kernel. Call this right before any 'reset fastboot' that
# leads to a RAM boot: it waits until the running system's uptime is >= MIN_UPTIME_S (default 120) s. Best effort: when ssh
# does not answer (tablet already in ABL, not booted yet, no USB network) it does not wait.
set -u
min=${MIN_UPTIME_S:-120}
tmo=${UPTIME_GATE_TMO:-/tmp/tmo.sh}
[ -x "$tmo" ] && tmo=("$tmo" 25) || tmo=()
out=$(${tmo[@]+"${tmo[@]}"} "$@" 'sysctl -n kern.boottime; date +%s' </dev/null 2>/dev/null) || out=""
bt=$(sed -n 's/.*{ sec = \([0-9][0-9]*\),.*/\1/p' <<< "$out" | head -1)
now=$(grep -E '^[0-9]{9,}$' <<< "$out" | tail -1)
if [ -z "$bt" ] || [ -z "$now" ]; then echo "uptime-gate: no ssh answer: no wait"; exit 0; fi
up=$((now - bt))
if (( up < min )); then
  w=$((min - up + 2)); echo "uptime-gate: uptime ${up} s < ${min} s: waiting ${w} s before reset fastboot"; sleep "$w"
else
  echo "uptime-gate: uptime ${up} s >= ${min} s"
fi
