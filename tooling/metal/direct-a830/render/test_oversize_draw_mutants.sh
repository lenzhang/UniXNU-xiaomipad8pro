#!/bin/bash
# SPDX-License-Identifier: MIT
# Source mutants of a render chunk's access record (oversize_draw_mutants.py).
# Each one must fail oversize-draw or the GMEM split-chunk check. A mutant that still passes is a
# rule that scenario does not pin. The mutants go into the staged copy the build compiles
# (build.sh rsyncs the sources there), never into the tree; the copy is restored, rebuilt
# and the scenario run green before this ends.
# Usage: test_oversize_draw_mutants.sh BUILD
#   BUILD  the meson build directory of `DIRECT_A830_ARCH=arm64 build.sh --test`
#          (out/direct-a830/arm64 of the worktree it ran in)
set -uo pipefail

here=$(cd "$(dirname "$0")" && pwd)
build=$(cd "${1:?usage: test_oversize_draw_mutants.sh BUILD}" && pwd) || exit 1
stage=$(cd "$build/../mesa/src/piano-direct-a830/render" && pwd) || exit 1
out="$build/oversize-draw-mutants"
mkdir -p "$out"
tests=src/piano-direct-a830/render/direct-render-tests
dylib=src/piano-direct-a830/libpiano_a830_direct.dylib
files=(DirectRenderEngine.cpp DirectRenderTransport.cpp DirectRenderMock.cpp)
export PIANO_METAL_DIRECT_RENDER=1 PIANO_DIRECT_RENDER_MODE=auto PIANO_TEST_NO_REAL_DEVICE=1

restore() { local f; for f in "${files[@]}"; do cp "$here/$f" "$stage/$f"; done; }
trap restore EXIT
# ninja's restat of git_sha1.h can end a build after its first edge: the second run finishes it.
rebuild() {
  ninja -C "$build" "$tests" "$dylib" && ninja -C "$build" "$tests" "$dylib" &&
    codesign --force --sign - --timestamp=none "$build/$tests" "$build/$dylib"
}
scenario() {
  local r="$build/src/piano-direct-a830" case_name=${1:-oversize-draw}
  "$r/render/direct-render-tests" "$case_name" "$r/render/DirectRenderTests.metallib" \
    "$r/render/DirectRenderTests.air" "$r/render/DirectScanoutKernels.air"
}

count=$(python3 "$here/oversize_draw_mutants.py" count) || exit 1
survived=0; failed=0
for ((i = 0; i < count; ++i)); do
  # One mutant at a time: the previous one's file may be another.
  restore
  IFS=$'\t' read -r _ file name _ < <(python3 "$here/oversize_draw_mutants.py" list | sed -n "$((i + 1))p")
  if ! python3 "$here/oversize_draw_mutants.py" apply "$here/$file" "$name" > "$stage/$file"; then
    echo "ERROR mutant $i ($name): its text is not in $file once"; failed=1; continue
  fi
  if ! rebuild > "$out/$i.build.log" 2>&1; then
    echo "ERROR mutant $i ($name): does not build ($out/$i.build.log)"; failed=1; continue
  fi
  case_name=oversize-draw
  if [ "$name" = "split chunks not retried with a trimmed record" ]; then
    case_name=gmem-chunking
  fi
  scenario "$case_name" > "$out/$i.log" 2>&1; status=$?
  if [ "$status" = 0 ] || grep -q "^PASS $case_name" "$out/$i.log"; then
    echo "SURVIVED mutant $i: $name ($out/$i.log)"; survived=1
  elif grep -q "^FAIL $case_name: " "$out/$i.log"; then
    echo "mutant $i: $name fails on [$(grep -m 1 "^FAIL $case_name: " "$out/$i.log" | cut -c 20-150)]"
  else
    echo "ERROR mutant $i ($name): ended with $status and no verdict ($out/$i.log)"; failed=1
  fi
done

restore
if rebuild > "$out/restore.build.log" 2>&1 && scenario > "$out/restore.log" 2>&1 &&
   scenario gmem-chunking >> "$out/restore.log" 2>&1; then
  echo "restored: the tree's own sources pass oversize-draw and gmem-chunking"
else
  echo "FAIL the restored build does not pass oversize-draw ($out/restore.log)"; failed=1
fi
trap - EXIT

if [ "$survived" = 0 ] && [ "$failed" = 0 ]; then
  echo "PASS mutants: $count of $count source mutants fail their render scenario"
else
  echo "FAIL mutants: a source mutant passed oversize-draw or did not build"
fi
[ "$failed" = 0 ] && [ "$survived" = 0 ]
