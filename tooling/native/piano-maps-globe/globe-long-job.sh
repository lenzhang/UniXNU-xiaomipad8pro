#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# On the tablet, as root, unlocked, no finger on the glass: Maps, started afresh, zoomed out to the whole globe with made-up fingers and
# flicked, twice, while the Metal driver writes down every render pass of Maps (time, size, counters) and the calls Maps made (draws, vertex
# counts). About 50 s. The fresh start matters: a driver that had too little room for the globe once has more until Maps ends.
# Two switches the driver already has; each is a file of root's in Maps' own temporary directory and is taken away at the end.
#   bash globe-long-job.sh OUT
set -u
out=${1:?usage: globe-long-job.sh OUT}; app=Maps; long=30000
[ "$(id -u)" = 0 ] || { echo "root only: the driver takes the switches from root alone" >&2; exit 1; }
user=$(stat -f %Su /dev/console); uid=$(id -u "$user"); home=$(dscl . -read "/Users/$user" NFSHomeDirectory | sed 's/^[^ ]* //')
dir="$home/Library/Containers/com.apple.$app/Data/tmp"
mkdir -p "$out" || exit 1
[ -d "$dir" ] || { echo "no $dir" >&2; exit 1; }
touch() { sysctl "machdep.piano_touch_inject=$1" > /dev/null || { echo "fingers refused" >&2; exit 1; }; }
arm() {   # arm SWITCH WORDS...
  new=$(mktemp "$dir/piano-new.XXXXXX") || { echo "cannot write in $dir" >&2; exit 1; }
  echo "${*:2}" > "$new"; chmod 644 "$new"; mv -f "$new" "$dir/$1.$app"
}
id=w568-$(date +%H%M%S)
trap 'for s in piano-gpu-profile piano-frontend-record; do grep -qs "token=$id" "$dir/$s.$app" && rm -f "$dir/$s.$app"; done' EXIT
flicks=""; for n in $(seq 15); do flicks="$flicks 30:1600,1350 90:1600,450 30:1600,400 260:"; done
kernel() { sysctl machdep.piano_gpu_frames machdep.piano_gpu_busy machdep.piano_gpu_cp_timing > "$out/kernel-$1.txt" 2>&1; }
kernel before
arm piano-frontend-record "token=$id seconds=33 max_mb=128"
for set in ras sp; do
  pid=$(pgrep -x "$app") && { kill "$pid"; sleep 2; }
  launchctl asuser "$uid" sudo -u "$user" open -a "$app"; sleep 0.8
  pgrep -x "$app" > /dev/null || { echo "$app did not start" >&2; exit 1; }
  arm piano-gpu-profile "token=$id-$set set=$set seconds=14 max_mb=32"
  sleep 1.5
  for n in 1 2 3 4 5 6 7; do touch "40:1300,700;1900,1300 250:1560,960;1640,1040 150:"; sleep 0.7; done
  touch "$flicks"; sleep 7.5
done
kernel after
sleep 2
for set in ras sp; do
  file="$dir/piano-gpu-profile.$app.$id-$set.txt"
  if [ ! -s "$file" ]; then echo "NO PASSES ($set)"; continue; fi
  cp "$file" "$out/passes-$set.txt" && rm -f "$file"
  echo "== $set: $(grep -c '^pass ' "$out/passes-$set.txt") passes; over 30 ms:"
  awk -v long=$long '/^pass /{for(i=1;i<=NF;i++)if($i~/^chunk_us=/){split($i,a,"=");if(a[2]+0>long)print}}' "$out/passes-$set.txt" | cut -c1-1500 | head -4
done
file="$dir/piano-frontend-record.$app.$id.pfr"
if [ -s "$file" ]; then cp "$file" "$out/maps.pfr" && rm -f "$file"; echo "calls: $(wc -l < "$out/maps.pfr") lines, $(tail -1 "$out/maps.pfr")"; else echo "NO CALLS"; fi
log show --last 2m --style compact --predicate '(subsystem == "com.unixnu.piano.direct" AND (category == "gpu-profile" OR category == "record")) OR (process == "kernel" AND eventMessage CONTAINS "R3b WORK")' > "$out/log.txt" 2>&1
echo "passes that overflowed (the driver's own count, every process):"
log show --last 2m --style compact --predicate 'subsystem == "com.unixnu.piano.direct" AND category == "encode"' |
  sed -nE 's/^.* ([A-Za-z]+)\[[0-9]+:.*(gmem_vsc_fallbacks=[0-9]+).*/\1 \2/p' | sort -u | tr '\n' ' '; echo
echo "kernel's longest jobs:"; grep -oE 'ext-max-us=[0-9]+' "$out/log.txt" | sort -t= -k2 -rn | head -3 | tr '\n' ' '; echo
