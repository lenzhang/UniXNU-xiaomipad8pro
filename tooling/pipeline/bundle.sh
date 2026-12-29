#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Stage the pinned DirectMetal release in the layout used by step36p16.
set -euo pipefail
OUT=${1:?usage: bundle.sh OUTDIR}
PACK=$(python3 tooling/build/fetch-enhancement-packs.py --pack directmetal)
NAME=$(python3 tooling/k27/plugin-name.py --header package/PianoA830/adreno830/NativeAdrenoABI.h --bundle)
B=$PACK/$NAME
codesign --verify --deep --strict "$B"
python3 tooling/build/check-bundle-paths.py "$B" --checkout "$PWD"
[ -z "$(find "$B" -name libvulkan_freedreno.dylib)" ] || { echo "Error: Vulkan driver inside bundle" >&2; exit 1; }

mkdir -p "$OUT"
rm -rf "$OUT/pure-direct" "$OUT/piano-direct-metal"
rm -f "$OUT/SOURCE_COMMIT.txt" "$OUT/SHA256SUMS" "$OUT/libpiano_a830_direct.dylib"
mkdir "$OUT/pure-direct" "$OUT/piano-direct-metal"
cp -Rp "$B" "$OUT/pure-direct/"
cp -p "$B/Contents/MacOS/libpiano_a830_direct.dylib" "$OUT/"
cp -p "$B"/Contents/MacOS/libpiano_a830_*.dylib "$PACK"/metallib/*.metallib "$OUT/piano-direct-metal/"
(cd "$OUT/piano-direct-metal" && shasum -a 256 -- * > SHA256SUMS)
(cd "$OUT" && find pure-direct piano-direct-metal libpiano_a830_direct.dylib -type f ! -name SHA256SUMS |
  LC_ALL=C sort | tr '\n' '\0' | xargs -0 shasum -a 256 > SHA256SUMS)
# The pipeline uses this final file as a completion marker for the checkout that pinned the pack.
git rev-parse HEAD > "$OUT/SOURCE_COMMIT.txt"
