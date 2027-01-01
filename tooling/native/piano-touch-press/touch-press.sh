#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# On the tablet, as root (ssh or a console: not the terminal under the finger): records one finger's contact for SECONDS into OUT.
# judge.py on the Mac reads the file. What the file holds is where the glass was touched: type nothing on it meanwhile.
#   bash touch-press.sh OUT [SECONDS (20)]
set -u
out=${1:?usage: touch-press.sh OUT [SECONDS]}; seconds=${2:-20}
[ "$(id -u)" = 0 ] || { echo "root only: machdep.piano_touch_trace" >&2; exit 1; }
sysctl -n machdep.piano_touch_trace > /dev/null || { echo "this driver has no machdep.piano_touch_trace" >&2; exit 1; }
before=$(sysctl -n machdep.piano_touch_trace | awk 'NF { n = $1 } END { print n + 0 }')
umask 077
echo "recording for $seconds s: put a finger on the glass, keep it still, then press harder and lighter a few times" >&2
end=$((SECONDS + seconds))
# The driver keeps the last 32 frames, a quarter of a second: read before they are gone, each kept once.
while [ "$SECONDS" -lt "$end" ]; do sysctl -n machdep.piano_touch_trace; sleep 0.05; done |
  awk -v last="$before" 'NF == 14 && $1 > last { last = $1; print }' > "$out"
echo "$(wc -l < "$out" | tr -d ' ') frames with a finger in $out" >&2
