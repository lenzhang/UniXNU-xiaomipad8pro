#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# On the tablet, as root, with any scene on the screen that goes on by itself: where a picture's GPU and CPU time goes in WindowServer.
# It touches neither the screen nor an app. passes.py on the Mac reads OUT.
#   bash passes-any.sh OUT [SECONDS (48)] [PROGRAM]
# 10 s untimed, then SECONDS in four equal stretches: as it is, with the CPU meter, as it is again, with the GPU meter (the GPU meter alone
# costs CPU time, so never both at once). 16 to 48 seconds, so a scene takes 66 s at most. PROGRAM: a process to look at as well (Photos).
set -u
export LC_ALL=C
usage='usage: passes-any.sh OUT [SECONDS] [PROGRAM]'
out=${1:?$usage}; seconds=${2:-48}; app=${3:-}
case $seconds in *[!0-9]*|'') echo "$usage" >&2; exit 2;; esac
seconds=$((10#$seconds))
[ "$seconds" -ge 16 ] || { echo "16 s is the least: four stretches of 4 s" >&2; seconds=16; }
[ "$seconds" -le 48 ] || { echo "48 s is the most: 66 s in all" >&2; seconds=48; }
part=$((seconds / 4))
[ "$(id -u)" = 0 ] || { echo "root only: the driver takes the switch from root alone" >&2; exit 1; }
if [ -e "$out/plain1.before.txt" ]; then echo "$out has a run already: give a new folder" >&2; exit 1; fi
mkdir -p "$out" || exit 1
pid_of() { ps -axo pid=,comm= | awk -v want="$1" '{ pid = $1; sub(/^ *[0-9]+ /, ""); n = split($0, part, "/"); if (part[n] == want) { print pid; exit } }'; }
server_pid=$(pid_of WindowServer); app_pid=
[ -n "$server_pid" ] || { echo "no WindowServer" >&2; exit 1; }

# The switch is a file in the temporary directory of the process, and the capture appears beside it. A sandboxed app has its own.
# WindowServer gives itself a folder of its own below the one getconf names; which one the driver sees depends on when it asked.
server_tmp=$(sudo -u _windowserver getconf DARWIN_USER_TEMP_DIR)
places="$server_tmp|WindowServer
${server_tmp%/}/WindowServer|WindowServer"
names=WindowServer
if [ -n "$app" ]; then
  app_pid=$(pid_of "$app")
  [ -n "$app_pid" ] || { echo "$app does not run" >&2; exit 1; }
  name=${app//[^A-Za-z0-9._-]/_}; names="$names $name"      # as the driver writes it
  user=$(ps -o user= -p "$app_pid" | tr -d ' '); home=$(dscl . -read "/Users/$user" NFSHomeDirectory | sed 's/^[^ ]* //')
  places="$places
$(sudo -u "$user" getconf DARWIN_USER_TEMP_DIR)|$name"
  program=$(ps -o comm= -p "$app_pid")
  bundle=$(plutil -extract CFBundleIdentifier raw "${program%/MacOS/*}/Info.plist" 2> /dev/null) && places="$places
$home/Library/Containers/$bundle/Data/tmp|$name"
fi
run=w547-$(date +%H%M%S)-$$
each() { echo "$places" | while IFS='|' read -r dir name; do [ -d "$dir" ] && "$1" "${dir%/}" "$name" "$2"; done; }
arm() {
  new=$(mktemp "$1/piano-gpu-profile.new.XXXXXX") || return
  echo "token=$run-$3 set=$([ "$3" = cpu ] && echo cpu || echo cost) format=compact seconds=$((part + 2)) max_mb=48" > "$new"
  chmod 644 "$new"; mv -f "$new" "$1/piano-gpu-profile.$2"
}
disarm() { grep -qs "token=$run-" "$1/piano-gpu-profile.$2" && rm -f "$1/piano-gpu-profile.$2"; }
running() { file="$1/piano-gpu-profile.$2.$run-$3.txt"; [ -s "$file" ] && ! tail -1 "$file" | grep -q '^end ' && echo "$2"; }
collect() { file="$1/piano-gpu-profile.$2.$run-$3.txt"; [ -s "$file" ] && cp "$file" "$out/$3.$2.txt" && chmod 644 "$out/$3.$2.txt"; }
sweep() { rm -f "$1/piano-gpu-profile.$2.$run-cpu.txt" "$1/piano-gpu-profile.$2.$run-gpu.txt"; }
poller=
put_back() { [ -z "$poller" ] || { kill "$poller"; wait "$poller"; } 2> /dev/null; poller=; each disarm -; each sweep -; }
trap put_back EXIT
trap 'exit 130' INT TERM HUP

snap() {
  {
    echo "at=$(date +%s.%N)"
    ps -o pid=,time=,comm= -p "$server_pid${app_pid:+,$app_pid}" | sed 's/^ */cpu /'
    for name in dpu_direct_scanout gpu_busy gpu_state gpu_idle_votes_state gpu_frames cpufreq_state; do
      echo "=== machdep.piano_$name ==="; sysctl -n "machdep.piano_$name"
    done
  } > "$out/$1.txt" 2>&1
}
stretch() { snap "$1.before"; sleep "$part"; snap "$1.after"; }
measured() {
  each arm "$1"
  sleep 1.2                      # the driver looks once a second
  stretch "$1"
  [ "$1" = cpu ] || sysctl -n machdep.piano_gpu_cp_timing > "$out/cp_timing.txt"
  each disarm -
  for _ in 1 2 3 4 5 6 7 8 9 10; do [ -n "$(each running "$1")" ] || break; sleep 0.25; done
  each collect "$1"
}

echo "10 s untimed, then $seconds s"
sleep 10
# The voted clock and the DDR vote, once a second as the kernel writes them.
( while :; do echo "at=$(date +%s) $(sysctl -n machdep.piano_gpu_state) | $(sysctl -n machdep.piano_gpu_idle_votes_state)"; sleep 1; done > "$out/clock.txt" 2>&1 ) &
poller=$!
stretch plain1
measured cpu
stretch plain2
measured gpu
put_back

failed=0
for name in $names; do
  for what in cpu gpu; do
    file="$out/$what.$name.txt"
    if [ ! -s "$file" ]; then
      echo "NO $what CAPTURE of $name (no picture in that time, or a driver that does not know the set). What the driver said:" >&2
      log show --last 2m --style compact --predicate 'subsystem == "com.unixnu.piano.direct" && category == "gpu-profile"' | grep "$name" | tail -3 >&2
      failed=1
    elif grep -q '^gpuprof .* status=' "$file"; then
      echo "REFUSED for $name: $(head -1 "$file")" >&2; failed=1
    else
      echo "$name $what: $(wc -l < "$file" | tr -d ' ') lines, $(tail -1 "$file")"
    fi
  done
done
exit "$failed"
