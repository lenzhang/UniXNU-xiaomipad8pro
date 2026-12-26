#!/bin/bash
# SPDX-License-Identifier: MIT
# Source mutants of the render encoder. Each one must fail a scenario of its list: render pass
# merging (pass_merge_mutants.py: pass-merging, maps-pass-trace) or binding snapshots
# (binding_snapshot_mutants.py: binding-snapshots), or of retirement (retirement_mutants.py:
# retired-owners), or of the command stream (command_stream_mutants.py: command-stream and the graphics
# tests). A mutant that still passes is a rule those scenarios do not pin.
# The mutants go into the staged copy the build compiles (build.sh rsyncs the
# sources there), never into the tree; the copy is restored, rebuilt and the scenarios run green
# before this ends.
# Usage: test_pass_merge_mutants.sh BUILD [snapshots|retirement|streams]
#   BUILD      the meson build directory of `build.sh --render-test` (out/direct-a830/<arch>)
#   snapshots  the binding-snapshots list instead of the pass-merging one; retirement: the retired-owners one
#   streams    the command-stream one
set -uo pipefail

here=$(cd "$(dirname "$0")/.." && pwd)
build=$(cd "${1:?usage: test_pass_merge_mutants.sh BUILD [snapshots|retirement|streams]}" && pwd) || exit 1
stage=$(cd "$build/../mesa/src/piano-direct-a830" && pwd) || exit 1
case "${2:-}" in
  "") mutants=pass_merge_mutants.py; cases=(pass-merging maps-pass-trace) ;;
  snapshots) mutants=binding_snapshot_mutants.py; cases=(binding-snapshots) ;;
  retirement) mutants=retirement_mutants.py; cases=(retired-owners) ;;
  streams) mutants=command_stream_mutants.py; cases=(command-stream graphics) ;;
  *) echo "usage: $0 BUILD [snapshots|retirement|streams]" >&2; exit 2 ;;
esac
export PYTHONDONTWRITEBYTECODE=1
out="$build/${mutants%.py}"
mkdir -p "$out"
tests=src/piano-direct-a830/render/direct-render-tests
graphics=src/piano-direct-a830/piano-direct-graphics-tests
dylib=src/piano-direct-a830/libpiano_a830_direct.dylib
list() { python3 "$here/render/$mutants" "$@"; }
files=()
while IFS= read -r f; do files+=("$f"); done < <(list list | cut -f2 | sort -u)
export PIANO_METAL_DIRECT_RENDER=1 PIANO_DIRECT_RENDER_MODE=auto PIANO_TEST_NO_REAL_DEVICE=1

restore() { local f; for f in "${files[@]}"; do cp "$here/$f" "$stage/$f"; done; }
trap restore EXIT
# ninja's restat of git_sha1.h can end a build after its first edge: the second run finishes it.
rebuild() {
  ninja -C "$build" "$tests" "$graphics" "$dylib" && ninja -C "$build" "$tests" "$graphics" "$dylib" &&
    codesign --force --sign - --timestamp=none "$build/$tests" "$build/$graphics" "$build/$dylib"
}
scenario() {
  local r="$build/src/piano-direct-a830"
  if [ "$1" = graphics ]; then
    "$build/$graphics" "$r/GraphicsFixtures.metallib" "$r/GraphicsFixtures.air" "$r/GraphicsGlobalLoop.air"
    return
  fi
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
all_pass() { local c; for c in "${cases[@]}"; do scenario "$c" || return 1; done; }
if rebuild > "$out/restore.build.log" 2>&1 && all_pass > "$out/restore.log" 2>&1; then
  echo "restored: the tree's own sources pass ${cases[*]}"
else
  echo "FAIL the restored build does not pass ($out/restore.log)"; failed=1
fi
trap - EXIT

if [ "$survived" = 0 ] && [ "$failed" = 0 ]; then
  echo "PASS mutants: $count of $count source mutants of $mutants fail ${cases[*]}"
else
  echo "FAIL mutants: a source mutant passed ${cases[*]} or did not build"
fi
[ "$failed" = 0 ] && [ "$survived" = 0 ]
