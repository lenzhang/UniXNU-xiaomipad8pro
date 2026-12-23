#!/bin/bash
# SPDX-License-Identifier: MIT
# gl-language-air.sh SOURCE.metal OUTPUT.air: compiles SOURCE to LLVM IR, states its module language as
# Apple's OpenGL front end does (!air.language_version = !{!"OpenGL GLSL", i32 1, i32 0, i32 0}) and
# assembles the AIR. Exactly one language node must be rewritten.
set -euo pipefail
source=$1 output=$2
ir="$output.metal.ll" gl="$output.gl.ll"
xcrun -sdk macosx metal -std=metal3.1 -mmacosx-version-min=14.0 -fno-fast-math -S -emit-llvm "$source" -o "$ir"
sed -E 's/^(![0-9]+ = !\{!)"Metal", i32 [0-9]+, i32 [0-9]+, i32 [0-9]+\}$/\1"OpenGL GLSL", i32 1, i32 0, i32 0}/' \
    "$ir" > "$gl"
[ "$(grep -c '"OpenGL GLSL", i32 1, i32 0, i32 0}$' "$gl")" = 1 ] || { echo "no single language node in $ir" >&2; exit 1; }
xcrun -sdk macosx metal -mmacosx-version-min=14.0 -c "$gl" -o "$output"
rm -f "$ir" "$gl"
