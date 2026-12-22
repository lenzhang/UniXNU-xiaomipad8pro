#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Instrument the core, the vendored processor, the HAL and its signed loader fixtures.
set -euo pipefail
cd "$(dirname "$0")"
out=$(mktemp -d "${TMPDIR:-/tmp}/piano-micns-host.XXXXXX")
trap 'rm -rf "$out"' EXIT
export ASAN_OPTIONS="${ASAN_OPTIONS:+$ASAN_OPTIONS:}halt_on_error=1"
export UBSAN_OPTIONS="${UBSAN_OPTIONS:+$UBSAN_OPTIONS:}halt_on_error=1"
rn=../third_party/rnnoise/src
audio=../../PianoAudio
cc=(clang -std=c11 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined
    -fno-sanitize-recover=all -fno-omit-frame-pointer -I.. -I"$audio" -I../third_party/rnnoise/include)
hal=(-DPIANO_MICNS_TEST_TAP ../PianoMicNS.c -framework CoreAudio -framework CoreFoundation -framework IOKit)
for src in rnn_data pitch celt_lpc; do
    "${cc[@]}" -c "$rn/$src.c" -o "$out/$src.o"
done
"${cc[@]}" -Wno-null-dereference -c "$rn/rnn.c" -o "$out/rnn.o"
core=(../MicNsCore.c "$out"/{rnn,rnn_data,pitch,celt_lpc}.o -lm)
"${cc[@]}" -Dmalloc=micns_test_malloc -Dcalloc=micns_test_calloc -c "$rn/denoise.c" -o "$out/alloc.o"
"${cc[@]}" -Dmalloc=micns_test_malloc -c "$rn/kiss_fft.c" -o "$out/fft.o"
"${cc[@]}" -DPIANO_MICNS_TEST_ALLOC micns_host.c "${core[@]}" "$out"/{alloc,fft}.o -o "$out/micns_host"
"$out/micns_host"

"${cc[@]}" -Dmalloc=stress_malloc -Dcalloc=stress_calloc -Dfree=stress_free \
    -Drnnoise_process_frame=stress_real_frame -c "$rn/denoise.c" -o "$out/stress.o"
python3 ../../../tooling/firmware/make-fwset-header.py --out-dir "$out"
graph=("$audio"/{AudioSpkProt,AudioMicNs,AudioVa,AudioSession,AudioAmps,Fs19xx,AudioSha256,AudioSequence,PianoAudioReach,PianoGpr,AudioSafety,AudioDspLink}.c
       "$out/PianoFwSets.c")
"${cc[@]}" -I"$out" micns_stress_host.c "${hal[@]}" "${core[@]}" "$rn/kiss_fft.c" "$out/stress.o" \
    "${graph[@]}" -o "$out/micns_stress_host"
"$out/micns_stress_host"

"${cc[@]}" -Drnnoise_process_frame=graph_real_frame -c "$rn/denoise.c" -o "$out/graph.o"
"${cc[@]}" -I"$out" micns_graph_host.c "${core[@]}" "$rn/kiss_fft.c" "$out/graph.o" \
    "$audio/AudioLive.c" "${graph[@]}" -o "$out/micns_graph_host"
"$out/micns_graph_host"

"${cc[@]}" plugin_io_host.c "${hal[@]}" "${core[@]}" "$rn"/{denoise,kiss_fft}.c -o "$out/plugin_io_host"
"$out/plugin_io_host"
"${cc[@]}" -arch arm64e plugin_host.c -framework CoreAudio -framework CoreFoundation -framework Security -o "$out/plugin_host"
"$out/plugin_host" "$(bash build-host-bundle.sh "$out/plugin_host" arm64e)"
"$out/plugin_host" --refused "$(bash build-host-bundle.sh "$out/plugin_host" arm64)"
