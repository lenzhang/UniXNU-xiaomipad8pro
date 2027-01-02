#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# On the tablet, as root, a page with video in front in Safari: who stands still when its video does (README.md). judge.py on the Mac reads OUT.
#   bash safari-video.sh OUT [SECONDS (40)] [switch]
# SECONDS: 10 to 50. switch: from the 10th second on, Finder and Safari come to the front in turn every 4 s, for Stage Manager.
set -u
export LC_ALL=C
usage='usage: safari-video.sh OUT [SECONDS] [switch]'
here=$(cd "$(dirname "$0")" && pwd)
out=${1:?$usage}; seconds=${2:-40}; switch=${3:-}
case $seconds in *[!0-9]*|'') echo "$usage" >&2; exit 2;; esac
seconds=$((10#$seconds))
[ "$seconds" -ge 10 ] && [ "$seconds" -le 50 ] && { [ -z "$switch" ] || [ "$switch" = switch ]; } || { echo "$usage" >&2; exit 2; }
[ "$(id -u)" = 0 ] || { echo "root only: up to v1.3.12 the decoder's times are for root alone" >&2; exit 1; }
[ ! -e "$out/kernel.txt" ] || { echo "$out has a run already: give a new folder" >&2; exit 1; }
mkdir -p "$out" || exit 1
user=$(stat -f %Su /dev/console); uid=$(id -u "$user")
as_user() { launchctl asuser "$uid" sudo -n -u "$user" "$@"; }
in_page() { as_user osascript -e 'on run argv' -e 'tell application "Safari" to do JavaScript (item 1 of argv) in front document' -e 'end run' "$1"; }
processes() { ps -axo pid=,lstart=,comm= | grep -E 'com\.apple\.WebKit\.(GPU|WebContent)$' | sed "s/^ */$1 /"; }

if ! in_page "$(cat "$here/probe.js")" > "$out/start.txt" 2>&1 || ! grep -q 'piano probe runs' "$out/start.txt"; then
  cat "$out/start.txt" >&2
  echo "Safari did not take the probe: Settings > Advanced > Show features for web developers, then Settings > Developer > Allow JavaScript from Apple Events." >&2
  exit 1
fi
snap() { echo "=== $1 at=$(date +%s.%N) ==="; sysctl -n machdep.piano_video_vt_state machdep.piano_video_timing machdep.piano_video_vt_timing; }
processes before > "$out/processes.txt"
snap before > "$out/decoder.txt" 2>&1
started=$(date +%s); next=10; front=Safari; turn=0
while now=$(($(date +%s) - started)); [ "$now" -lt "$seconds" ]; do
  # The decoder's counters four times a second. 256 pictures are in the trace, 1.8 s at 144 Hz: one look in four misses none.
  { echo "=== at=$(date +%s.%N) ==="
    sysctl -n machdep.piano_video_vt_state | grep -oE 'frames-in [0-9]+ frames-out [0-9]+ errors [0-9]+'
    sysctl -n machdep.piano_video_direct_state | grep -oE 'no-destination [0-9]+'
    [ $((turn++ % 4)) != 0 ] || sysctl -n machdep.native_gop_flip_trace | grep '^#'; } >> "$out/kernel.txt" 2>&1
  if [ -n "$switch" ] && [ "$now" -ge "$next" ]; then
    if [ "$front" = Safari ]; then front=Finder; else front=Safari; fi
    echo "$(date +%s.%N) $front" >> "$out/switches.txt"
    as_user open -a "$front"
    next=$((next + 4))
  fi
  sleep 0.2
done
snap after >> "$out/decoder.txt" 2>&1
processes after >> "$out/processes.txt"
if [ "$front" != Safari ]; then as_user open -a Safari; fi
in_page 'clearInterval(window.pianoProbe.timer); window.pianoProbe.text()' > "$out/page.txt" 2> "$out/page-error.txt"
if ! grep -q '^probe 1 ' "$out/page.txt"; then
  echo "NO RECORD of the page: it was loaded again or left in the meantime, or its process ended (processes.txt)" >&2; exit 1
fi
echo "$(grep -c ' state ' "$out/page.txt") states, $(grep -c ' event ' "$out/page.txt") events, $(grep -c '^===' "$out/kernel.txt") looks at the kernel"
