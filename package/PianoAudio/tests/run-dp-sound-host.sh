#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# The external display's sound: the ownership model alone (dp_sound_host.cpp) and the driver's code (dp_sound_play_host.cpp),
# optimised and with ASan and UBSan, the two builds side by side.
set -eu
D=$(cd "$(dirname "$0")/../../.." && pwd)
. "$D/tooling/pipeline/compute.sh"
if elsewhere "$0" "$@"; then exit 0; fi
p=$(cd "$(dirname "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/dp-sound.XXXXXXXX")
trap 'rm -r -- "$out"' EXIT
run() {
  local mode=$1 o=$out/$1 unit test
  shift
  mkdir "$o"
  local flags=(-Wall -Wextra -Werror -I "$p" -I "$p/../PianoDp" -I "$p/../include" "$@")
  for unit in AudioSequence PianoAudioReach PianoGpr AudioDisplay; do
    "${CC:-cc}" -std=c11 "${flags[@]}" -c "$p/$unit.c" -o "$o/$unit.o"
  done
  "${CXX:-c++}" -std=c++20 "${flags[@]}" "$p/tests/dp_sound_host.cpp" "$o"/*.o -o "$o/dp_sound_host" &
  "${CXX:-c++}" -std=c++20 "${flags[@]}" "$p/tests/dp_sound_play_host.cpp" "$o"/*.o -o "$o/dp_sound_play_host"
  wait "$!"
  for test in dp_sound_host dp_sound_play_host; do
    "$o/$test" >"$o/said"
    echo "$mode $(cat "$o/said")"
  done
}
run opt -O2 &
opt=$!
run san -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer &
san=$!
status=0
wait "$opt" || status=1
wait "$san" || status=1
exit "$status"
