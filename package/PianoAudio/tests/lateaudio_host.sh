#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Run inside the composed source tree. All data comes from the audio fixtures.
set -euo pipefail
cd "$(dirname "$0")/.."
work=$(mktemp -d "$PWD/tests/lateaudio.build.XXXXXX")
trap 'rm -r -- "$work"' EXIT
export TMPDIR="$work"
flags=(-Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -I. -I../include -I../PianoPower -I"$work")
python3 -B ../../tooling/firmware/make-fwset-header.py --sets tests/fixtures/fwsets --out-dir "$work"
objects=()
for source in AudioLive.c AudioSpkProt.c AudioMicNs.c AudioVa.c AudioSession.c AudioAmps.c Fs19xx.c AudioSha256.c \
              "$work/PianoFwSets.c" AudioSequence.c PianoAudioReach.c PianoGpr.c AudioSafety.c AudioDspLink.c; do
  object="$work/$(basename "$source").o"
  "${CC:-cc}" -std=c11 "${flags[@]}" -c "$source" -o "$object"
  objects+=("$object")
done
# Extract only the loader. No MMIO code, IOKit headers or hardware libraries.
sed -n '/^struct Partition {/,/^\/\/ The battery.s voltage:/p' AudioBoard.cpp > "$work/lateaudio_loader.inc"
"${CXX:-c++}" -std=c++20 "${flags[@]}" -pthread tests/lateaudio_storage.cpp "${objects[@]}" -lm -o "$work/storage"
"$work/storage"
"${CXX:-c++}" -std=c++20 "${flags[@]}" -DPUBLISHED -Wno-unused-function -Wno-unused-variable -pthread tests/lateaudio_storage.cpp "${objects[@]}" -lm -o "$work/own"
python3 -B tests/spk_own_file_test.py "$work"
"$work/own"
python3 -B tests/spk_own_file_test.py "$work"
for test in lateaudio_session lateaudio_mic lateaudio_live; do
  "${CC:-cc}" -std=c11 "${flags[@]}" "tests/$test.c" "${objects[@]}" -lm -o "$work/$test"
  "$work/$test"
done
