#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build the probe's freestanding Hexagon v75 fixture with clang and ld.lld.
set -euo pipefail
dir=$(cd "$(dirname "$0")" && pwd)
out=${1:-"$dir/../../../out/fastrpc"}
mkdir -p "$out"
"${HEXAGON_CLANG:-clang}" --target=hexagon -mcpu=hexagonv75 -O2 -ffreestanding -fPIC \
    -c "$dir/tests/calculator_skel.c" -o "$out/calculator_skel.o"
"${HEXAGON_LD:-ld.lld}" -shared --hash-style=sysv -z max-page-size=4096 \
    -T "$dir/tests/calculator_skel.ld" -soname libcalculator_skel.so \
    "$out/calculator_skel.o" -o "$out/libcalculator_skel.so"
