#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2027, Leo Zhang.
# On the tablet, as root, the screen unlocked: the test picture of middle-line for 30 s at a display size, and what the display counted
# meanwhile (W-572). About 40 s. The earlier size comes back with the end of the picture.
#   bash middle-line.sh [W H]   2800 1869 ("1400 x 935"), 3600 2403, 2400 1602, 2000 1335 or 3200 2136, the panel's own
set -u
export LC_ALL=C PATH=/usr/bin:/bin:/usr/sbin:/sbin
here=$(cd "$(dirname "$0")" && pwd); w=${1:-2800}; h=${2:-1869}
[ "$(id -u)" = 0 ] || { echo "root only" >&2; exit 1; }
user=$(stat -f %Su /dev/console); id=$(id -u "$user")
hz=$(sysctl -n machdep.piano_dpu_idle_state | tr ' ' '\n' | sed -n 's/^selected_hz=//p')
counts() {
  { sysctl -n machdep.piano_dpu_present_timing; echo; sysctl -n machdep.piano_dpu_direct_scanout; } | tr -d '\0' | tr ' ' '\n' |
    grep -E '^(halves_|edge_late_flush|edge_no_lines|latch_timeouts|hits=|fallbacks=|dpu-scale=|dpu-underrun=)'
}
echo "$(sysctl -n kern.bootargs | tr ' ' '\n' | grep '^piano-version=') $w x $h at $hz Hz"
before=$(counts)
launchctl asuser "$id" sudo -n -u "$user" "$here/middle-line" "$w" "$h" "$hz" || { echo "VOID: no picture"; exit 1; }
after=$(counts)
echo "--- before"; echo "$before"; echo "--- after"; echo "$after"
echo "--- halves"
paste -d ' ' <(echo "$before" | sed -n 's/^halves_[^=]*=//p' | tr '/' '\n') <(echo "$after" | sed -n 's/^halves_[^=]*=//p' | tr '/' '\n') |
  awk 'NF == 2 { n[NR] = $2 - $1 } END {
    if (!(4 in n)) print "NOT COUNTED: this kernel is older than W-572"
    else if (n[2] + n[3]) printf "APART: left late %d, right late %d, together %d\n", n[2], n[3], n[1]
    else if (n[1]) printf "TOGETHER: %d pictures, %d without an answer\n", n[1], n[4]
    else if (n[4]) printf "NO ANSWER: this display processor does not name the address it reads (%d pictures): the film decides\n", n[4]
    else print "NO PICTURES went straight to the panel" }'
echo "--- kernel log"
dmesg | grep -E 'RGB scaler|underrun' | tail -6 | cut -c1-230
