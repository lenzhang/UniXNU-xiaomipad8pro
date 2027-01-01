#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# On the tablet, as root, unlocked, no finger on the glass: Maps at its smallest zoom (the whole globe), flicked with made-up fingers, and
# whether the panel went black while the GPU was busy. Reads the kernel's log and the flip trace, changes nothing. About 55 s.
#   bash never-black.sh [nozoom: Maps shows the globe already]
# Exit: 0 pass, 1 black, 2 could not run, 3 the GPU was never busy long enough to tell.
set -u
[ "$(id -u)" = 0 ] || { echo "root only: machdep.piano_touch_inject" >&2; exit 2; }
user=$(stat -f %Su /dev/console); uid=$(id -u "$user")
launchctl asuser "$uid" sudo -u "$user" open -a Maps; sleep 3
pgrep -x Maps > /dev/null || { echo "Maps did not start" >&2; exit 2; }
out=$(mktemp -d) || exit 2
reader=
trap 'touch "$out/stop"; [ -z "$reader" ] || wait "$reader"; rm -rf "$out"' EXIT
touches() { sysctl "machdep.piano_touch_inject=$1" > /dev/null || { echo "the touch screen refused the fingers (muted, or a finger on the glass)" >&2; exit 2; }; }
start=$(date '+%Y-%m-%d %H:%M:%S')
last=$(sysctl -n machdep.native_gop_flip_trace | sed -n 's/^#\([0-9]*\) .*/\1/p' | tail -1)
# The trace holds 256 presents, two seconds at 120 Hz: read before it wraps, each present kept once.
( while [ ! -e "$out/stop" ]; do sysctl -n machdep.native_gop_flip_trace; sleep 0.5; done | awk '/^#/ && !seen[$1]++' > "$out/presents" ) &
reader=$!
if [ "${1:-}" != nozoom ]; then
  for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14; do touches "40:1300,700;1900,1300 250:1560,960;1640,1040 150:"; sleep 0.7; done
fi
flicks=; for _ in $(seq 12); do flicks="$flicks 30:1600,1350 90:1600,450 30:1600,400 260:"; done
for _ in 1 2 3; do touches "$flicks"; sleep 6; done
touch "$out/stop"; wait "$reader"; reader=
log show --start "$start" --style compact --predicate 'processID == 0 AND (eventMessage CONTAINS "could not be copied" OR eventMessage CONTAINS "R3b WORK")' > "$out/log" 2> /dev/null
black=$(grep -c 'black until the next one' "$out/log"); held=$(grep -c 'it stays on the panel' "$out/log")
longest=$(grep -oE 'ext-max-us=[0-9]+' "$out/log" | cut -d= -f2 | sort -n | tail -1); longest=${longest:-0}
boot=$(awk -v last="${last:-0}" 'substr($1, 2) + 0 > last && / boot /' "$out/presents" | wc -l | tr -d ' ')
grep 'could not be copied' "$out/log" | head -5
echo "longest GPU job of an app: $((longest / 1000)) ms; the panel kept its frame: $held log lines; cleared to black: $black; shown from the boot framebuffer: $boot of $(wc -l < "$out/presents" | tr -d ' ') presents"
if [ "$black" -gt 0 ]; then echo "FAIL: the panel was black"; exit 1; fi
if [ "$longest" -lt 900000 ] && [ "$held" = 0 ]; then echo "NOT TRIED: no GPU job near one second; turn the globe by hand and run again with nozoom"; exit 3; fi
echo "PASS: the GPU was busy and the panel was never cleared"
