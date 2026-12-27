#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
p=${1:-"$here/.."}
build=$(mktemp -d "${TMPDIR:-$PWD}/n49.XXXXXXXX")
trap 'rm -r -- "$build"' EXIT
flags=(-Wall -Wextra -Werror -O0 -g -fsanitize=address,undefined -fno-sanitize-recover=all -I"$p" -I"$build")
sed -n '/^OSArray \*PianoAudioDevice::controls() const {/,/^}/p' "$p/PianoAudioDevice.cpp" > "$build/controls.inc"
c++ -std=c++20 "${flags[@]}" "$here/n49_source.cpp" -o "$build/source"
"$build/source"
python3 -B "$here/../../../tooling/firmware/make-fwset-header.py" --sets "$p/tests/fixtures/fwsets" --out-dir "$build"
sources=(AudioLive AudioSpkProt AudioMicNs AudioVa AudioSession AudioAmps Fs19xx AudioSha256 AudioSequence PianoAudioReach PianoGpr AudioSafety AudioDspLink)
objects=()
for file in "${sources[@]/#/$p/}" "$build/PianoFwSets"; do
    cc -std=c11 "${flags[@]}" -c "$file.c" -o "$build/${file##*/}.o"
    objects+=("$build/${file##*/}.o")
done
sed -n '/^AudioInbox gInbox;/,/^const PianoAdspClient kClient/{ /^const PianoAdspClient kClient/!p; }' "$p/AudioDsp.cpp" > "$build/irq.inc"
c++ -std=c++20 "${flags[@]}" "$here/n49_irq.cpp" "${objects[@]}" -lm -o "$build/irq"
"$build/irq"
for test in n49_reopen n49_link n49_rebind; do
    cc -std=c11 "${flags[@]}" -I"$p/tests" "$here/$test.c" "${objects[@]}" -lm -o "$build/$test"
    "$build/$test"
done
case $(uname -m) in
    arm64|aarch64) ;;
    *) echo "SKIP n49_device (PianoAudioDevice.cpp's AArch64 instructions)"; exit 0;;
esac
sed -n '/^void PianoAudioDevice::outputReady(/,/^void PianoAudioDevice::engineMain(/{ /^void PianoAudioDevice::engineMain(/!p; }' "$p/PianoAudioDevice.cpp" > "$build/device.inc"
cc -std=c11 "${flags[@]}" -I"$p/tests" -c "$here/n49_paced.c" -o "$build/period.o"
c++ -std=c++20 "${flags[@]}" "$here/n49_device.cpp" "$build/period.o" "${objects[@]}" -lm -o "$build/period"
"$build/period"
