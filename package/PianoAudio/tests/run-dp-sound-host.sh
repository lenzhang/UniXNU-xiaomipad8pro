#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
set -eu
p=$(cd "$(dirname "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/dp-sound.XXXXXXXX")
trap 'rm -r -- "$out"' EXIT
for mode in opt san; do
  flags=(-Wall -Wextra -Werror -I "$p" -I "$p/../PianoDp" -I "$p/../include")
  if [[ $mode == san ]]; then
    flags+=(-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
  else
    flags+=(-O2)
  fi
  for unit in AudioSequence PianoAudioReach PianoGpr; do
    "${CC:-cc}" -std=c11 "${flags[@]}" -c "$p/$unit.c" -o "$out/$unit.o"
  done
  "${CXX:-c++}" -std=c++20 "${flags[@]}" "$p/tests/dp_sound_host.cpp" "$out"/*.o -o "$out/test"
  "$out/test"
done
