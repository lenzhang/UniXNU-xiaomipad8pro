#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# pad-judge.sh PAD NEW_KERNEL OUT: after an install that did not end well, can the pad be used? Changes nothing but the login.
# Exit 0: yes, on the new kernel. 2: it runs another kernel. 1: no (no ssh, a CPU missing, no desktop, or a panic report).
set -uo pipefail
PAD=${1:?usage: pad-judge.sh PAD NEW_KERNEL OUT}; NEW=${2:?}; OUT=${3:?}
mkdir -p "$OUT"
source "$(dirname "$0")/pad.sh"      # U ssh with SSH_OPTS: -o ConnectTimeout=8 -o ServerAliveInterval=4 -o ServerAliveCountMax=3
runs=""
for i in $(seq "$(tries 36)"); do
    runs=$(kernel); [[ -n $runs ]] && break
    in_fastboot && { echo 'it is in its bootloader'; exit 1; }
    nap 5
done
[[ -n $runs ]] || { echo 'no ssh in 3 minutes'; exit 1; }
[[ $runs == "$NEW" ]] || { echo "it runs kernel $runs"; exit 2; }
[[ $(U 'sysctl -n hw.activecpu' | word) == 8 ]] || { echo 'a CPU is missing'; exit 1; }
has_desktop || login judge
has_desktop || { echo "no desktop (uid, WindowServer, Finder: $(desktop))"; exit 1; }
panics=$(U "find /Library/Logs/DiagnosticReports -maxdepth 1 -name '*panic*' -mmin -40 | wc -l" | word)
[[ $panics == 0 ]] || { echo "${panics:-unread} panic reports in 40 minutes"; exit 1; }
echo 'usable on the new kernel'
