#!/bin/bash
# build.sh [OUTDIR] [--cli-only]: builds PianoGpuBench.app (arm64, macOS 15+, ARC, ad hoc signed) into OUTDIR (default: ./out beside
# this script), then OUTDIR/SHA256SUMS (every file of the payload) and OUTDIR/piano-gpubench.tgz (the payload: the bundle, the bare
# piano-gpubench and SHA256SUMS; the tablet payload).
# OUTDIR/piano-gpubench is the same source linked without the bundle: the headless modes (--alloc-climb, --purgeable-test,
# --wire-hold) need no app bundle and no GUI session, which is how they run over ssh (tooling/native/mem-headroom-run.sh runs it).
# --cli-only builds that binary alone (no bundle, no tgz: the host tests).
# Shaders: Contents/Resources/PianoGpuBench.metal always (runtime newLibraryWithSource:); Contents/Resources/default.metallib too when
# this host's `xcrun metal` works (the app prefers it unless --runtime-shaders). The build log says which.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=$here/out
cli_only=
for a in "$@"; do case $a in --cli-only) cli_only=1 ;; -*) ;; *) out=$a ;; esac; done
mkdir -p "$out"; out=$(cd "$out" && pwd)
app=$out/PianoGpuBench.app
cli=$out/piano-gpubench
rm -f "$cli"
sdk=$(xcrun --sdk macosx --show-sdk-path)
frameworks=(-framework AppKit -framework Metal -framework QuartzCore -framework CoreVideo -framework CoreGraphics)
xcrun clang -x objective-c -fobjc-arc -O2 -g0 -arch arm64 -mmacosx-version-min=15.0 -isysroot "$sdk" -Wall -Wextra -Wno-unused-parameter \
  "${frameworks[@]}" -o "$cli" "$here/PianoGpuBench.m"
xattr -c "$cli" 2>/dev/null || true
codesign -f -s - --timestamp=none "$cli"
codesign --verify --strict --verbose=1 "$cli"
echo "build: $cli (headless modes: --alloc-climb, --purgeable-test, --wire-hold)"
if [ -n "$cli_only" ]; then exit 0; fi
rm -rf "$app" "$out/SHA256SUMS" "$out/piano-gpubench.tgz"
mkdir -p "$app/Contents/MacOS" "$app/Contents/Resources"
xcrun clang -x objective-c -fobjc-arc -O2 -g0 -arch arm64 -mmacosx-version-min=15.0 -isysroot "$sdk" -Wall -Wextra -Wno-unused-parameter \
  "${frameworks[@]}" -o "$app/Contents/MacOS/PianoGpuBench" "$here/PianoGpuBench.m"
cp "$here/Info.plist" "$app/Contents/Info.plist"
cp "$here/PianoGpuBench.metal" "$app/Contents/Resources/PianoGpuBench.metal"
if xcrun --sdk macosx metal --version >/dev/null 2>&1; then
  tmp=$(mktemp -d)
  xcrun --sdk macosx metal -c -mmacosx-version-min=15.0 -o "$tmp/PianoGpuBench.air" "$here/PianoGpuBench.metal"
  xcrun --sdk macosx metallib -o "$app/Contents/Resources/default.metallib" "$tmp/PianoGpuBench.air"
  rm -rf "$tmp"
  echo "build: shaders precompiled (Contents/Resources/default.metallib) + source"
else
  echo "build: shaders source only (xcrun metal unavailable on this host): the app compiles them at run time (shaders=runtime)"
fi
xattr -cr "$app"
codesign -f -s - --timestamp=none "$app"
codesign --verify --strict --verbose=1 "$app"
(cd "$out" && { find PianoGpuBench.app -type f; echo piano-gpubench; } | LC_ALL=C sort | xargs shasum -a 256 > SHA256SUMS)
(cd "$out" && COPYFILE_DISABLE=1 tar czf piano-gpubench.tgz PianoGpuBench.app piano-gpubench SHA256SUMS)
echo "build: $app"
(cd "$out" && shasum -a 256 piano-gpubench.tgz)
