#!/bin/bash
# SPDX-License-Identifier: MIT
# GAP-g2 batch inventory: compile every function of the Apple system
# metallibs through the Direct host build (tools/direct-batch-compile.c).
#
# Usage:   tooling/metal/direct-a830/tools/run-direct-batch-compile.sh [name-filter...]
# Env:     DIRECT_FIRST_RAW      extracted IPSW root (required)
#          DIRECT_FIRST_RESULTS  TSV output directory (required)
#          DIRECT_A830_ARCH      host build arch (default arm64)
#
# Writes results/<name>.tsv per metallib and concatenates every row into
# results/all.tsv (one header). Order: SkyLight, QuartzCore, CoreImage,
# MPS. Builds the host tools and the stub pair when they are missing.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../../.." && pwd)
out="$root/out/direct-a830"
arch=${DIRECT_A830_ARCH:-arm64}
build="$out/$arch"
driver="$build/src/piano-direct-a830/piano-direct-batch-compile"
raw=${DIRECT_FIRST_RAW:?set DIRECT_FIRST_RAW to the extracted IPSW root}
results=${DIRECT_FIRST_RESULTS:?set DIRECT_FIRST_RESULTS to the TSV output directory}
stub="$out/stub-shaders.metallib"

if [ ! -x "$driver" ]; then
  echo "== building the host tools ($arch)" >&2
  DIRECT_A830_MESA_GIT="$out/mesa.git" DIRECT_A830_ARCH="$arch" \
    "$root/tooling/metal/direct-a830/build.sh" >&2
  ninja -C "$build" src/piano-direct-a830/piano-direct-batch-compile >&2
fi

if [ ! -f "$stub" ] || [ "$here/stub-shaders.metal" -nt "$stub" ]; then
  echo "== building the stub pair" >&2
  xcrun -sdk macosx metal -std=metal3.1 -mmacosx-version-min=14.0 \
    -c "$here/stub-shaders.metal" -o "$out/stub-shaders.air"
  xcrun -sdk macosx metallib "$out/stub-shaders.air" -o "$stub"
fi

inputs=()
sl="$raw/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/Resources/SkyLightShaders.air64.metallib"
qc="$raw/System/Library/Frameworks/QuartzCore.framework/Versions/A/Resources/default.metallib"
ci="$raw/System/Library/Frameworks/CoreImage.framework"
mps="$raw/System/Library/Frameworks/MetalPerformanceShaders.framework/Versions/A/Frameworks"
[ -f "$sl" ] && inputs+=("SkyLightShaders|$sl")
[ -f "$qc" ] && inputs+=("QuartzCore-default|$qc")
# The framework's top-level CoreImage.metallib symlink dangles in the
# extraction (no Versions/Current); read the revision directory directly.
[ -f "$ci/Versions/A/CoreImage.metallib" ] && inputs+=("CoreImage|$ci/Versions/A/CoreImage.metallib")
for f in "$ci"/Versions/A/Resources/*.metallib; do
  [ -f "$f" ] || continue
  inputs+=("CoreImage-$(basename "$f" .metallib)|$f")
done
for d in "$mps"/*/Versions/A/Resources/default.metallib; do
  [ -f "$d" ] || continue
  fw=${d#"$mps"/}; fw=${fw%%/*}; fw=${fw%.framework}
  inputs+=("$fw-default|$d")
done

mkdir -p "$results"
printf 'metallib\tfunction\tstage\tresult\tlayer\terror\tmetrics\n' > "$results/all.tsv"
total_ok=0 total_fail=0 total_skip=0
for entry in ${inputs[@]+"${inputs[@]}"}; do
  name=${entry%%|*}
  path=${entry#*|}
  if [ $# -gt 0 ]; then
    keep=0
    for filter in "$@"; do
      case "$name" in *"$filter"*) keep=1 ;; esac
    done
    [ "$keep" = 1 ] || continue
  fi
  tsv="$results/$name.tsv"
  echo "== $name: $path" >&2
  "$driver" "$path" "$tsv" "$stub"
  tail -n +2 "$tsv" >> "$results/all.tsv"
  ok=$(awk -F '\t' '$4 == "OK"' "$tsv" | wc -l | tr -d ' ')
  fail=$(awk -F '\t' '$4 == "FAIL"' "$tsv" | wc -l | tr -d ' ')
  skip=$(awk -F '\t' '$4 == "SKIP"' "$tsv" | wc -l | tr -d ' ')
  echo "== $name: OK=$ok FAIL=$fail SKIP=$skip" >&2
  total_ok=$((total_ok + ok)); total_fail=$((total_fail + fail)); total_skip=$((total_skip + skip))
done
echo "== TOTAL: OK=$total_ok FAIL=$total_fail SKIP=$total_skip -> $results/all.tsv"