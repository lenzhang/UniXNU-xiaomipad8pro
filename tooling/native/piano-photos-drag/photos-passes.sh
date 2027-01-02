#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# On the tablet, as root, with Photos in front showing its library, photos-drag.sh beside this file: the same scroll for 10 s as it is,
# then for 20 s while the driver writes down every render pass of WindowServer and Photos. About 40 s. passes.py on the Mac reads OUT.
#   bash photos-passes.sh OUT [SET (cost; work, sp, ras or cp for the whole set of that name)]
set -u
here=$(cd "$(dirname "$0")" && pwd)
out=${1:?usage: photos-passes.sh OUT [SET]}; set_name=${2:-cost}; app=Photos; seconds=15
[ "$(id -u)" = 0 ] || { echo "root only: the driver takes the switch from root alone" >&2; exit 1; }
user=$(stat -f %Su /dev/console); home=$(dscl . -read "/Users/$user" NFSHomeDirectory | sed 's/^[^ ]* //')
pgrep -x "$app" > /dev/null || { echo "open $app first" >&2; exit 1; }
mkdir -p "$out" || exit 1
# The switch is a file in the temporary directory of the process. An app in a sandbox has its own; where it looks is in its log line
# ("gpu-profile: trigger ..."). Both places of the app get the file, and only the one it reads answers.
server=$(sudo -u _windowserver getconf DARWIN_USER_TEMP_DIR)
places="$server|WindowServer
$(sudo -u "$user" getconf DARWIN_USER_TEMP_DIR)|$app
$home/Library/Containers/com.apple.$app/Data/tmp|$app"
token=w547-$(date +%H%M%S)
each() { echo "$places" | while IFS='|' read -r dir name; do [ -d "$dir" ] && "$1" "${dir%/}" "$name"; done; }
arm() {
  new=$(mktemp "$1/piano-gpu-profile.new.XXXXXX") || return
  echo "token=$token set=$set_name format=compact seconds=$seconds max_mb=48" > "$new"
  chmod 644 "$new"; mv -f "$new" "$1/piano-gpu-profile.$2"
}
disarm() { grep -qs "token=$token " "$1/piano-gpu-profile.$2" && rm -f "$1/piano-gpu-profile.$2"; }
collect() {
  file="$1/piano-gpu-profile.$2.$token.txt"
  [ -s "$file" ] && cp "$file" "$out/passes.$2.txt" && rm -f "$file"
}
trap 'each disarm' EXIT
bash "$here/photos-drag.sh" "$out/plain" 1 || exit 1
each arm
bash "$here/photos-drag.sh" "$out/measured" 2 || exit 1
sysctl -n machdep.piano_gpu_cp_timing > "$out/cp_timing.txt"
each disarm
each collect
for name in WindowServer "$app"; do
  file="$out/passes.$name.txt"
  if [ ! -s "$file" ]; then
    echo "NO CAPTURE of $name. What the driver said:" >&2
    log show --last 1m --style compact --predicate 'subsystem == "com.unixnu.piano.direct" && category == "gpu-profile"' | grep "$name" | tail -3 >&2
  elif grep -q '^gpuprof .* status=' "$file"; then
    echo "REFUSED for $name: $(head -1 "$file")" >&2
  else
    echo "$name: $(grep -c '^p ' "$file") passes, $(tail -1 "$file")"
  fi
done
[ -s "$out/passes.WindowServer.txt" ] && [ -s "$out/passes.$app.txt" ]
