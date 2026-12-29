#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build the host-only h16 simulation (ane_h16_sim.m: ane_h16_ir and ane_h16_sim.dylib, with the helper's CPU child) and cpu_segment.
# usage: build-h16-sim.sh OUT_DIR
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
out="${1:?usage: build-h16-sim.sh OUT_DIR}"
mkdir -p "$out"
cd "$here"
flags=(-arch arm64 -O2 -Wall -Wextra -Werror -DACCELERATE_NEW_LAPACK)
objs=() graph=() pids=()
for c in anecore anestore aneworker anecpu anecut aneport anereader anegraph_flat anegraph anemil anehwx; do
    xcrun clang "${flags[@]}" -DPIANO_ANE_SELFCHECK -c -o "$out/sim-$c.o" "../$c.c" & pids+=($!)
    objs+=("$out/sim-$c.o")
    case $c in anegraph|anemil|anehwx) graph+=("$out/sim-$c.o");; esac
done
for p in "${pids[@]}"; do wait "$p"; done
xcrun clang "${flags[@]}" -o "$out/piano-ane-cpu" ../anecpu_child.c -framework CoreFoundation -framework IOSurface
xcrun clang "${flags[@]}" -fobjc-arc -DANE_H16_IR -o "$out/ane_h16_ir" ane_h16_sim.m -framework Foundation -framework IOSurface
xcrun clang "${flags[@]}" -fobjc-arc -dynamiclib -o "$out/ane_h16_sim.dylib" ane_h16_sim.m "${objs[@]}" \
    -framework Foundation -framework IOSurface -framework CoreFoundation -lcompression
xcrun clang "${flags[@]}" -fobjc-arc -o "$out/cpu_segment" cpu_segment.m ../anegraph_cpu.c "${graph[@]}" \
    -framework Foundation -framework Accelerate -framework CoreFoundation
rm -f "${objs[@]}"
codesign -s - -f "$out/ane_h16_ir" "$out/ane_h16_sim.dylib" "$out/piano-ane-cpu" "$out/cpu_segment" 2>/dev/null
