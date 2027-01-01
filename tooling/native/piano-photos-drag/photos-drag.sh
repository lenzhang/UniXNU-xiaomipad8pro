#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# On the tablet, as root, with Photos in front showing its library: a finger that is not there scrolls it for about 30 s, and what the
# panel was given meanwhile goes to OUT. judge.py on the Mac reads that folder.
#   bash photos-drag.sh OUT [ROUNDS (3)]
set -u
out=${1:?usage: photos-drag.sh OUT [ROUNDS]}; rounds=${2:-3}
[ "$(id -u)" = 0 ] || { echo "root only: machdep.piano_touch_inject" >&2; exit 1; }
[ "$(sysctl -n machdep.piano_dpu_idle_state | tr ' ' '\n' | sed -n 's/^selected_hz=//p')" = 120 ] || { echo "choose 120 Hz first" >&2; exit 1; }
mkdir -p "$out" || exit 1
counters() { for name in dpu_direct_scanout gpu_busy gpu_state gpu_frames; do echo "=== machdep.piano_$name ==="; sysctl -n "machdep.piano_$name"; done; }
# Ten swipes one way, ten back. A segment with as many contacts as the one before is a straight move.
script=
for from_to in "1700 500" "500 1700"; do
  set -- $from_to
  for _ in 1 2 3 4 5 6 7 8 9 10; do script="$script 10:1600,$1 260:1600,$2 180:"; done
done
rm -f "$out/stop"
# The trace holds 256 presents, two seconds at 120 Hz: read before it wraps, each present kept once.
( while [ ! -e "$out/stop" ]; do sysctl -n machdep.native_gop_flip_trace; sleep 0.5; done | awk '/^#/ && !seen[$1]++ { print; fflush() }' > "$out/pictures.txt" ) &
reader=$!
counters > "$out/before.txt"
for _ in $(seq "$rounds"); do
  sysctl "machdep.piano_touch_inject=$script" > /dev/null || { echo "the touch screen refused the script (muted, or a finger on the glass)" >&2; touch "$out/stop"; exit 1; }
  sleep 10
done
counters > "$out/after.txt"
touch "$out/stop"; wait "$reader"; rm -f "$out/stop"
sysctl -n machdep.piano_touch_inject | tr ' ' '\n' | grep -A12 'last=' | tr '\n' ' '; echo
echo "$(wc -l < "$out/pictures.txt") presents in $out"
