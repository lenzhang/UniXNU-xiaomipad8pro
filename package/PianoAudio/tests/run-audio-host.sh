#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
set -euo pipefail

P=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
D=$(cd "$P/../.." && pwd)
. "$D/tooling/pipeline/compute.sh"
if [ "$#" -ne 0 ] && { [ "$#" -ne 2 ] || [ "$1" != --out ]; }; then
  echo "usage: $0 [--out DIR]" >&2
  exit 2
fi
temp_dir=$(mktemp -d "${TMPDIR:-/tmp}/piano-audio-host.XXXXXX")
trap 'rm -r -- "$temp_dir"' EXIT
build_dir=${2:-$temp_dir}
mkdir -p "$build_dir"
TMPDIR="$temp_dir" nice -n 19 bash "$P/tests/n49-host.sh"

# The known-set tables the amp verdict (AudioAmps.c) and the preset test consult, from the test fixtures
# (tests/fixtures/fwsets: a "test" set pinning the synthetic preset and the os3 default as AudioSha256.c pins it).
mkdir -p "$build_dir/gen"
python3 "$P/../../tooling/firmware/make-fwset-header.py" --sets "$P/tests/fixtures/fwsets" --out-dir "$build_dir/gen"

# PIANO_AUDIO_HOST_OPT (default -O1) and PIANO_AUDIO_HOST_SANITIZE=0 (default 1: ASan and UBSan) select a variant, e.g. -O2 with
# and without the sanitizers.
checks=("${PIANO_AUDIO_HOST_OPT:--O1}" -g -Wall -Wextra -Werror)
[ "${PIANO_AUDIO_HOST_SANITIZE:-1}" = 0 ] || checks+=('-fsanitize=address,undefined' -fno-sanitize-recover=all)
export ASAN_OPTIONS="${ASAN_OPTIONS:+$ASAN_OPTIONS:}halt_on_error=1"
export UBSAN_OPTIONS="${UBSAN_OPTIONS:+$UBSAN_OPTIONS:}halt_on_error=1"

C=("${CC:-cc}" -std=c11 "${checks[@]}" -I "$P" -I "$build_dir/gen")
run_test() {
  local test=$1
  shift
  "${C[@]}" "$P/tests/$test.c" "$@" -lm -o "$build_dir/$test"
  "$build_dir/$test"
}

# Two tests need macOS: CoreFoundation, <mach/message.h>.
if [ "$(uname -s)" = Darwin ]; then
  "${CXX:-c++}" -std=c++20 "${checks[@]}" "$P/tests/level_dictionary_host.cpp" \
    -framework CoreFoundation -o "$build_dir/level_dictionary_host"
  "$build_dir/level_dictionary_host"
  run_test control_host
else
  echo "SKIP level_dictionary_host, control_host (they need macOS)"
fi
if elsewhere "$0" "$@"; then exit 0; fi

"${CXX:-c++}" -std=c++20 "${checks[@]}" -I "$P" "$P/tests/audio_host.cpp" -o "$build_dir/audio_host"
"$build_dir/audio_host"

# The Speaker/Mic open and level/mute gates (AudioClientGate.h): the decisions against IOUserClient stand-ins, and their calls at
# PianoAudioDevice.cpp's two entry points (newUserClient on the owning task, setProperties on the caller's), reads never gated.
grep -q 'pianoaudio::deviceOpener(owningTask)' "$P/PianoAudioDevice.cpp" \
  || { echo "FAIL PianoAudioDevice::newUserClient does not judge the owning task (AudioClientGate.h)" >&2; exit 1; }
grep -q 'pianoaudio::deviceControlsRefused(current_task(), ' "$P/PianoAudioDevice.cpp" \
  || { echo "FAIL PianoAudioDevice::setProperties does not judge the caller (AudioClientGate.h)" >&2; exit 1; }
if grep -Eq '(getProperty|copyProperty)\(.*\) *(const)? *override' "$P/PianoAudioDevice.cpp"; then
  echo "FAIL PianoAudioDevice.cpp overrides a property read: reads stay open (AudioClientGate.h)" >&2; exit 1
fi
"${CXX:-c++}" -std=c++20 "${checks[@]}" -I "$P" -I "$P/tests/gate_stubs" "$P/tests/client_gate_host.cpp" -o "$build_dir/client_gate_host"
"$build_dir/client_gate_host"

# The live owner waits for no console: its lines go through the queue, so neither it nor its hardware code calls IOLog.
if grep -n 'IOLog(' "$P/AudioDsp.cpp" "$P/AudioBoard.cpp" "$P/AudioLive.c" "$P/AudioAmps.c" "$P/AudioVa.c"; then
  echo "FAIL a line above is printed on the audio owner's thread: use piano_audio_log (AudioLogQueue.h)" >&2; exit 1
fi
"${CXX:-c++}" -std=c++20 "${checks[@]}" -pthread "$P/tests/log_queue_host.cpp" -o "$build_dir/log_queue_host"
"$build_dir/log_queue_host"


reach=("$P/PianoAudioReach.c" "$P/PianoGpr.c")
sequence=("$P/AudioSequence.c" "${reach[@]}")
amp_drivers=("$P/Fs19xx.c" "$P/AudioSha256.c")
fwsets=("$build_dir/gen/PianoFwSets.c")   # the fixture tables AudioAmps.c consults for a non-stock preset
amps=("$P/AudioAmps.c" "${amp_drivers[@]}" "${fwsets[@]}")
session=("$P/AudioSession.c" "${amps[@]}" "${sequence[@]}" "$P/AudioSafety.c" "$P/AudioDspLink.c")
live=("$P/AudioSpkProt.c" "$P/AudioMicNs.c" "$P/AudioVa.c" "${session[@]}")
micns=("$P/AudioMicNs.c" "$P/AudioSpkProt.c" "${sequence[@]}")

run_test gpr_host "${micns[@]}"
"$build_dir/gpr_host" --fixture > "$build_dir/gpr-transcript.json"
python3 -B "$P/../../tooling/audio/gpr-validate.py" "$build_dir/gpr-transcript.json"
python3 -B "$P/../../tooling/audio/test-gpr-validator.py" "$build_dir/gpr-transcript.json"
run_test audioreach_host "${reach[@]}"
run_test sequence_host "${sequence[@]}"
run_test micns_dsp_host "${micns[@]}"
run_test spkprot_host "$P/AudioSpkProt.c" "${sequence[@]}"
run_test fs19xx_host "${amp_drivers[@]}"
run_test amps_host "${amps[@]}"
run_test pcm_host "$P/AudioSafety.c"
run_test timing_host
run_test dsplink_host "$P/AudioDspLink.c" "$P/PianoGpr.c"
run_test session_host "${session[@]}"
run_test live_host "$P/AudioLive.c" "${live[@]}"
run_test amp_loss_host "$P/AudioLive.c" "${live[@]}"
run_test volfloor_host "$P/AudioLive.c" "${live[@]}"
# These fixtures include AudioLive.c directly.
run_test prime_host "${live[@]}"
run_test mic_fifo_host "${live[@]}"
run_test duplex_schedule_host "${live[@]}"
run_test duplex_cold_open_host "${live[@]}"
run_test va_host "$P/AudioVa.c"
run_test txmacro_host "$P/AudioTxMacro.c" "$P/AudioVa.c"
run_test micpath_host
run_test tap_host

# The amplifiers' GENI FIFO transport; the timing and threaded GLINK suites reuse the live simulator against the real transport.
stress_objects=()
for source in "$P/AudioLive.c" "${live[@]}" "$P/../PianoPower/QcomGlink.c"; do
  object="$temp_dir/$(basename "$source" .c).o"
  "${C[@]}" -c "$source" -o "$object"
  stress_objects+=("$object")
done
for test in amp_bus_host duplex_timing_model_host audio_glink_spkprot_stress_host; do
  "${CXX:-c++}" -std=c++20 "${checks[@]}" -pthread "$P/tests/$test.cpp" "${stress_objects[@]}" -lm -o "$build_dir/$test"
  "$build_dir/$test"
done

# The private files that come late, and the speaker file of the tablet's own (AudioSpkOwn.h).
bash "$P/tests/lateaudio_host.sh"

# The same bus across a system sleep: AudioBoard.cpp's own Bus and boardBusPower.
python3 -B - "$P/AudioBoard.cpp" "$temp_dir/bus_power.inc" <<'PY'
import sys
source = open(sys.argv[1]).read()
def cut(head, end):
    at = source.index(head)
    return source[at:source.index(end, at) + len(end)]
open(sys.argv[2], 'w').write(cut('struct Bus {\n', '\nBus gBus;\n') + cut('void boardBusPower(bool on)\n', '\n}\n'))
PY
"${CXX:-c++}" -std=c++20 "${checks[@]}" -DPIANO_BUS_POWER="\"$temp_dir/bus_power.inc\"" "$P/tests/bus_power_host.cpp" -o "$build_dir/bus_power_host"
"$build_dir/bus_power_host"

# Match build-esp.py's FAT32 image with 4096-byte sectors, one per cluster.
"${C[@]}" -I "$P/../PianoPower" "$P/tests/preset_host.c" "$P/AudioPreset.c" "${amps[@]}" "$P/../PianoPower/FatVolume.c" -o "$build_dir/preset_host"
if command -v mformat >/dev/null && command -v mmd >/dev/null && command -v mcopy >/dev/null; then
  mkdir "$temp_dir/esp"
  "$build_dir/preset_host" --write "$temp_dir/esp"
  image="$temp_dir/esp.img"
  mformat -C -F -S 5 -M 4096 -T 70000 -h 1 -s 1 -c 1 -i "$image" ::
  mmd -i "$image" ::/EFI ::/EFI/UniXNU
  for f in "$temp_dir/esp"/*; do
    mcopy -i "$image" "$f" "::/EFI/UniXNU/$(basename "$f")"
  done
  "$build_dir/preset_host" "$image"
else
  "$build_dir/preset_host"
  echo "SKIP preset_host FAT image (requires mtools)" >&2
fi
