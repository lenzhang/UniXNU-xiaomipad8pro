#!/bin/bash
# SPDX-License-Identifier: MIT
# host.sh OUT WORK: judge the precise float functions of a built Direct compiler by its final ir3. No device.
# OUT is build.sh's output (out/direct-a830); WORK is a directory of this run's own. The table of each compile
# mode is WORK/MODE.txt. DYLIB names another build of the library, such as one without patch 0081.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=$1 work=$2
dylib=${DYLIB:-$out/arm64/src/piano-direct-a830/libpiano_a830_direct.dylib}
mkdir -p "$work"
[ -s "$work/vectors.tsv" ] || python3 -B "$here/reference.py" "$work/vectors.tsv"
clang -std=gnu11 -O1 -I"$here/../.." -I"$out/mesa/src/piano-direct-a830/piano" "$here/capture.c" "$dylib" \
    -Wl,-rpath,"$(dirname "$dylib")" -o "$work/capture"
clang++ -std=c++20 -O2 -Wall -Wextra -Werror -ffp-contract=off "$here/host.cpp" -o "$work/host"
one() {   # the mode, and the flags that make it
    local at=$work/$1 mode=$1; shift
    rm -rf "$at.isa" "$at.spv"; mkdir -p "$at.isa" "$at.spv"
    xcrun -sdk macosx metal "$@" "$here/probes.metal" -o "$at.metallib"
    PIANO_DIRECT_DUMP_ISA=$at.isa nice -n 19 "$work/capture" "$at.metallib" "$at.spv"
    nice -n 19 "$work/host" "$work/vectors.tsv" "$at" "$mode" > "$at.txt"
}
one precise -fno-fast-math -ffp-contract=off & a=$!
one contract -fno-fast-math -ffp-contract=fast & b=$!
one arcp -fno-fast-math -ffp-contract=off -freciprocal-math & c=$!
one noarcp -ffast-math -fno-reciprocal-math & d=$!
one fast -ffast-math & e=$!
bad=0
for job in $a $b $c $d $e; do wait "$job" || bad=1; done
for mode in precise contract arcp noarcp fast; do tail -n 1 "$work/$mode.txt"; done
exit $bad
