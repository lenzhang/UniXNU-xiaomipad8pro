#!/bin/bash
# SPDX-License-Identifier: MIT
# Source mutants of the draw-state rules (draw_state_mutants.py). Each one must fail one of the
# cases below. A mutant that still passes them all is a rule they do not pin. The mutants go into the staged copy the build compiles (build.sh rsyncs the sources there), never
# into the tree; the copy is restored, rebuilt and every case runs green before this ends.
# Usage: test_draw_state_mutants.sh BUILD
#   BUILD  the meson build directory of `build.sh --render-test` (out/direct-a830/<arch>)
set -uo pipefail

here=$(cd "$(dirname "$0")/.." && pwd)
build=$(cd "${1:?usage: test_draw_state_mutants.sh BUILD}" && pwd) || exit 1
stage=$(cd "$build/../mesa/src/piano-direct-a830" && pwd) || exit 1
out="$build/draw-state-mutants"
mkdir -p "$out"
tests=src/piano-direct-a830/render/direct-render-tests
table=src/piano-direct-a830/piano-register-table-tests
dylib=src/piano-direct-a830/libpiano_a830_direct.dylib
cases=(register-table draw-state-groups state-blocks private-scratch-ring)
list() { python3 "$here/render/draw_state_mutants.py" "$@"; }
files=()
while IFS= read -r f; do files+=("$f"); done < <(list list | cut -f2 | sort -u)
export PIANO_METAL_DIRECT_RENDER=1 PIANO_DIRECT_RENDER_MODE=auto PIANO_TEST_NO_REAL_DEVICE=1

restore() { local f; for f in "${files[@]}"; do cp "$here/$f" "$stage/$f"; done; }
trap restore EXIT
# ninja's restat of git_sha1.h can end a build after its first edge: the second run finishes it.
rebuild() {
  ninja -C "$build" "$tests" "$table" "$dylib" && ninja -C "$build" "$tests" "$table" "$dylib" &&
    codesign --force --sign - --timestamp=none "$build/$tests" "$build/$table" "$build/$dylib"
}
scenario() {
  local r="$build/src/piano-direct-a830"
  if [ "$1" = register-table ]; then "$build/$table"; return; fi
  "$r/render/direct-render-tests" "$1" "$r/render/DirectRenderTests.metallib" \
    "$r/render/DirectRenderTests.air" "$r/render/DirectScanoutKernels.air"
}

count=$(list count) || exit 1
survived=0; failed=0
for ((i = 0; i < count; ++i)); do
  restore
  IFS=$'\t' read -r _ file name < <(list list | sed -n "$((i + 1))p")
  if ! list apply "$here/$file" "$name" > "$stage/$file"; then
    echo "ERROR mutant $i ($name): its text is not in $file once"; failed=1; continue
  fi
  if ! rebuild > "$out/$i.build.log" 2>&1; then
    echo "ERROR mutant $i ($name): does not build ($out/$i.build.log)"; failed=1; continue
  fi
  verdict=
  for case_name in "${cases[@]}"; do
    scenario "$case_name" > "$out/$i.$case_name.log" 2>&1 && continue
    verdict=$(grep -m 1 '^FAIL ' "$out/$i.$case_name.log" | cut -c 1-150)
    [ -n "$verdict" ] || verdict="$case_name ended without a verdict"
    break
  done
  if [ -z "$verdict" ]; then
    echo "SURVIVED mutant $i: $name"; survived=1
  else
    echo "mutant $i: $name fails on [$verdict]"
  fi
done

restore
: > "$out/restore.log"
restored=1
rebuild > "$out/restore.build.log" 2>&1 || restored=0
for case_name in "${cases[@]}"; do scenario "$case_name" >> "$out/restore.log" 2>&1 || restored=0; done
if [ "$restored" = 1 ]; then
  echo "restored: the tree's own sources pass ${cases[*]}"
else
  echo "FAIL the restored build does not pass ($out/restore.log)"; failed=1
fi
trap - EXIT

if [ "$survived" = 0 ] && [ "$failed" = 0 ]; then
  echo "PASS mutants: $count of $count source mutants fail a draw-state case"
else
  echo "FAIL mutants: a source mutant passed every case or did not build"
fi
[ "$failed" = 0 ] && [ "$survived" = 0 ]
