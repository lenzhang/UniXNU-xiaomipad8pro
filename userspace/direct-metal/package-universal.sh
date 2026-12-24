#!/bin/bash
# SPDX-License-Identifier: MIT
# Link the same Pure Direct frontend objects as standalone libraries, then
# link a universal c179 plugin that loads the frontend from its MacOS folder.
set -euo pipefail
if [ "$#" -ne 3 ]; then
    echo "usage: $0 ARM64-PURE-BUILD ARM64E-PURE-BUILD NEW-DESTINATION" >&2
    exit 2
fi
mkdir "$3"
dst=$(cd "$3" && pwd)
tmp=$(mktemp -d "$dst/.link.XXXXXXXX")
trap 'rm -rf "$tmp"' EXIT
repo=$(cd "$(dirname "$0")/../.." && pwd)
header="$2/work/piano/package/PianoA830/adreno830/NativeAdrenoABI.h"
[ -f "$header" ] || header="$repo/package/PianoA830/adreno830/NativeAdrenoABI.h"
bundle_name=$(python3 "$repo/tooling/k27/plugin-name.py" --header "$header" --bundle)
bundle="$dst/$bundle_name"
mac="$bundle/Contents/MacOS"
mkdir -p "$mac"
cp "$2/$bundle_name/Contents/Info.plist" "$bundle/Contents/"
cp -R "$2/$bundle_name/Contents/Resources" "$bundle/Contents/"
diff -qr "$1/$bundle_name/Contents/Resources" "$bundle/Contents/Resources"
for arch in arm64 arm64e; do
    dir=$1
    if [ "$arch" = arm64e ]; then dir=$2; fi
    objects="$dir/build/plugin"
    slice="$tmp/$arch"
    mkdir "$slice"
    cp "$dir/$bundle_name/Contents/MacOS/libpiano_a830_direct.dylib" "$slice/"
    flags=(-target "$arch-apple-macos14.0" -Wl,-dead_strip,-S
           -framework Foundation -framework Metal -framework IOSurface -framework IOKit
           -framework CoreFoundation -F "$dir/work/piano/package/NativeSoftMetal/frameworks"
           -framework IOGPU -lobjc)
    xcrun clang++ "${flags[@]}" -dynamiclib -install_name @loader_path/libPianoDirectMetal.dylib \
        -o "$slice/libPianoDirectMetal.dylib" "$objects/direct-metal.o" "$slice/libpiano_a830_direct.dylib"
    xcrun clang++ "${flags[@]}" -bundle -o "$slice/NativeAdrenoMetal" "$objects/plugin.o" \
        "$slice/libPianoDirectMetal.dylib" "$slice/libpiano_a830_direct.dylib"
done
for name in libPianoDirectMetal.dylib libpiano_a830_direct.dylib NativeAdrenoMetal; do
    file="$mac/$name"
    xcrun lipo -create "$tmp/arm64/$name" "$tmp/arm64e/$name" -output "$file"
    for arch in arm64 arm64e; do xcrun lipo -verify_arch "$arch" "$file"; done
    codesign --force --sign - --timestamp=none "$file"
done
codesign --force --sign - --timestamp=none "$bundle"
codesign --verify --all-architectures --deep --strict "$bundle"
cp "$mac"/*.dylib "$dst/"
