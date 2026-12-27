#!/bin/bash
# SPDX-License-Identifier: MIT
# add.sh CRATE: put these tests in a staged metal2vulkan crate.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
tests="$1/src/tests"
mkdir -p "$tests/slim_system"
for unit in tables caller constants waits; do
    xcrun -sdk macosx metal -std=metal4.1 -mmacosx-version-min=26.0 -c "$here/$unit.metal" -o "$tests/slim_system/$unit.air"
done
for version in 26.2 27.0 27.3; do
    xcrun -sdk macosx metal -std=metal4.0 -mmacosx-version-min=$version $([ $version = 27.3 ] && echo -DLINEAR) \
        -c "$here/products.metal" -o "$tests/slim_system/products.$version.air"
done
cp "$here"/{held,lists_textures,lists_buffers,products,constants,waits}.rs "$tests/"
for child in engine_pointer_cells:held:held engine_pointer_cells:constants:constants engine_pointer_cells:waits:waits \
    engine_handles:lists:lists_textures engine_buffer_table:lists:lists_buffers engine_matmul2d:products:products; do
    IFS=: read -r parent name file <<< "$child"
    printf '\nmod %s { include!("%s.rs"); }\n' "$name" "$file" >> "$tests/$parent.rs"
done
