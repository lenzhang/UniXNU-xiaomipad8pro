#!/bin/bash
# Relink NativeAdrenoMetal (frontend 0001..0022) over a new bridge archive:
# an exact replication of build-turnip-a830.sh step 5 (wt-combined175 @ 5673e143),
# with the link going straight to the FINAL output name so the linker-signed
# identifier is clean (the script's $EXE.new staging leaks into the identifier).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../../.." && pwd)
. "$REPO/tooling/k27/probe.sh"
. "$REPO/tooling/pipeline/ccache.sh"
usage() {
  echo "usage: $0 PREPARED-DIR BRIDGE-ARCHIVE [DIRECT-DYLIB TURNIP-ICD]" >&2
  echo "       $0 --no-vulkan-icd PREPARED-DIR DIRECT-DYLIB" >&2
  exit 2
}
PURE=0
if [ "${1:-}" = --no-vulkan-icd ]; then
  PURE=1
  shift
  [ "$#" = 2 ] || usage
else
  [ "$#" = 2 ] || [ "$#" = 4 ] || usage
fi
S=$(cd "$1" && pwd)
BRIDGE=()
DIRECT_INPUT=
ICD_INPUT=
if [ "$PURE" = 1 ]; then
  DIRECT_INPUT=$2
else
  BRIDGE=("$2")
  if [ "$#" = 4 ]; then
    DIRECT_INPUT=$3
    ICD_INPUT=$4
  fi
fi
ARCH=${PIANO_BUNDLE_ARCH:-arm64e}
case "$ARCH" in arm64|arm64e) ;; *) usage ;; esac
SANITIZE=${PIANO_BUNDLE_SANITIZE:-none}
case "$SANITIZE" in none|address|address,undefined|thread) ;; *) usage ;; esac
D=$S/work/piano
# The header the Direct sources below are compiled against; the prepared tree (work/piano) carries none.
BUNDLE_NAME=$(python3 "$REPO/tooling/k27/plugin-name.py" --header "$REPO/package/PianoA830/adreno830/NativeAdrenoABI.h" --bundle)
P=$D/tooling/metal/turnip-a830
U=$S/work/frontend
O=$S/build
EXE=$S/NativeAdrenoMetal
DIRECT=$HERE/direct
# The marker of prepare-bridge.sh (c178, c179) or prepare-unified-lineage.py (installed-direct) picks the pins and the patches.
probe_answer RELEASE "release marker of the prepared directory" 'c178|c179|installed-direct' cat "$S/release"
INSTALLED=0
if [ "$RELEASE" = installed-direct ]; then INSTALLED=1; fi
DIRECT_LINK=()
if [ -n "$DIRECT_INPUT" ]; then
  FINAL_BUNDLE=$S/$BUNDLE_NAME
  [ ! -e "$FINAL_BUNDLE" ] || { echo "output already exists: $FINAL_BUNDLE" >&2; exit 1; }
  xcrun lipo -verify_arch "$ARCH" "$DIRECT_INPUT"
  if [ -n "$ICD_INPUT" ]; then xcrun lipo -verify_arch "$ARCH" "$ICD_INPUT"; fi
  BUNDLE_STAGE=$(mktemp -d "$S/.native-bundle.XXXXXXXX")
  trap 'rm -rf "$BUNDLE_STAGE"' EXIT
  BUNDLE=$BUNDLE_STAGE/$BUNDLE_NAME
  EXE=$BUNDLE/Contents/MacOS/NativeAdrenoMetal
  mkdir -p "$BUNDLE/Contents/MacOS"
  direct_library=$BUNDLE/Contents/MacOS/libpiano_a830_direct.dylib
  # The compiler that Metal's compiler service loads for the driver: its neighbour, never linked (DirectCompilerService.inc).
  compiler_library=$BUNDLE/Contents/MacOS/libpiano_a830_compiler.dylib
  cp "$DIRECT_INPUT" "$direct_library"
  cp "$(dirname "$DIRECT_INPUT")/libpiano_a830_compiler.dylib" "$compiler_library"
  xcrun lipo -verify_arch "$ARCH" "$compiler_library"
  for library in "$direct_library" "$compiler_library"; do
    # Rust's prebuilt arm64 standard library leaves a Mach-O archive debug map.
    if codesign -d "$library" 2>/dev/null; then
      codesign --remove-signature "$library"
    fi
    xcrun strip -S "$library"
  done
  mkdir -p "$BUNDLE/Contents/Resources"
  cp "$(dirname "$DIRECT_INPUT")/gpu_bvh.metallib" "$BUNDLE/Contents/Resources/gpu_bvh.metallib"
  if [ -n "$ICD_INPUT" ]; then
    cp "$ICD_INPUT" "$BUNDLE/Contents/MacOS/libvulkan_freedreno.dylib"
  fi
  for library in "$direct_library" "$compiler_library"; do
    xcrun install_name_tool -id "@loader_path/${library##*/}" "$library"
    codesign --force --sign - --timestamp=none "$library"
  done
  DIRECT_LINK=("$direct_library")
fi

sha() { shasum -a 256 "$1" | cut -d' ' -f1; }
apply_patch_file() {
  local input=$1; shift
  LC_ALL=C /usr/bin/patch -f -s -F 0 -V never -r /dev/null "$@" < "$input" || {
    echo "patch did not apply: $(basename "$input")" >&2
    return 1
  }
}

FRONTEND_ID=$(python3 -B "$REPO/tooling/kernel/build-kernel.py" --hash-tree "$U")
FRONTEND_PIN=075b2387cf5d73df7733994b47e855f3a0736ac468e7d8c72a0438694504a50a
if [ "$INSTALLED" = 1 ]; then
  FRONTEND_PIN=829c1c85a2f80bc16c2e80dd6943d4384c40760fce90c082b008bb7d22f783c7
fi
[ "$FRONTEND_ID" = "$FRONTEND_PIN" ] || { echo "FRONTEND_DIR digest mismatch" >&2; exit 1; }
if [ "$PURE" = 0 ]; then
  xcrun lipo -verify_arch "$ARCH" "${BRIDGE[0]}"
  BRIDGE_ID=$(sha "${BRIDGE[0]}")
  echo "bridge $BRIDGE_ID"
fi

export DEVELOPER_DIR=${DEVELOPER_DIR:-$(xcode-select -p)}
SDK=$(xcrun --sdk macosx --show-sdk-path)
mkdir -p "$O/plugin"

CXX=(xcrun clang++ -target "$ARCH-apple-macos14.0" -isysroot "$SDK" -fobjc-arc -O2 -std=c++17 -Wno-deprecated-declarations -c
     -x objective-c++ -I "$U" -I "$P/frontend" "-ffile-prefix-map=$O/plugin=." "-ffile-prefix-map=$P=." "-ffile-prefix-map=$U=.")
if [ -n "$piano_ccache" ]; then CXX=("$piano_ccache" "${CXX[@]}"); fi
CXX+=(-fno-objc-msgsend-selector-stubs)
if [ "$INSTALLED" = 1 ]; then
  CXX+=(-I "$P" -Wno-unguarded-availability-new)
fi
if [ ${#DIRECT_LINK[@]} -gt 0 ]; then
  CXX+=(-std=c++20 -I "$DIRECT" -I "$REPO/tooling/metal/direct-a830" -I "$REPO/tooling/metal/turnip-a830/frontend"
        -I "$REPO/package/PianoA830/adreno830" -I "$REPO/package/NativeGopDisplay"
        "-ffile-prefix-map=$HERE=." "-ffile-prefix-map=$REPO=.")
fi
if [ "$PURE" = 1 ]; then CXX+=(-DPIANO_NO_VULKAN_ICD=1); fi
SANITIZER_LINK=()
if [ "$SANITIZE" != none ]; then
  CXX+=(-fsanitize="$SANITIZE" -fno-omit-frame-pointer)
  runtime=$(xcrun clang++ --print-resource-dir)/lib/darwin
  sanitizer_runtime=asan
  if [ "$SANITIZE" = thread ]; then sanitizer_runtime=tsan; fi
  SANITIZER_LINK=(-no_compact_unwind "$runtime/libclang_rt.${sanitizer_runtime}_osx_dynamic.dylib" -rpath "$runtime")
  if [ "$SANITIZE" = address,undefined ]; then
    CXX+=(-fsanitize-undefined-strip-path-components=100)
    SANITIZER_LINK+=("$runtime/libclang_rt.ubsan_osx_dynamic.dylib")
  fi
fi
compile_file() {
  local source=$1 output=$2
  shift 2
  if [ "$SANITIZE" = none ]; then
    "${CXX[@]}" "$@" "$source" -o "$output"
  else
    # Sanitizer source locations and lambda names use the spelling seen by Clang.
    (cd "$(dirname "$source")" && "${CXX[@]}" "$@" "$(basename "$source")" -o "$output")
  fi
}

# plugin.o: repo-owned plugin source + plugin/*.patch in order
PLUGIN_SRC=$P/plugin/NativeAdrenoMetalPlugin.mm
PLUGIN_PATCHES=()
for p in "$P"/plugin/*.patch; do [ -f "$p" ] && PLUGIN_PATCHES+=("$p"); done
if [ ${#PLUGIN_PATCHES[@]} -gt 0 ]; then
  cp "$PLUGIN_SRC" "$O/plugin/plugin.mm.new"
  for p in "${PLUGIN_PATCHES[@]}"; do apply_patch_file "$p" "$O/plugin/plugin.mm.new"; done
  if [ ${#DIRECT_LINK[@]} -gt 0 ]; then
    if [ "$INSTALLED" = 1 ]; then
      apply_patch_file "$DIRECT/plugin-installed.patch" "$O/plugin/plugin.mm.new"
    else
      apply_patch_file "$DIRECT/plugin.patch" "$O/plugin/plugin.mm.new"
    fi
  fi
  cmp -s "$O/plugin/plugin.mm.new" "$O/plugin/plugin.mm" || cp "$O/plugin/plugin.mm.new" "$O/plugin/plugin.mm"
  rm -f "$O/plugin/plugin.mm.new"
  PLUGIN_SRC=$O/plugin/plugin.mm
fi
compile_file "$PLUGIN_SRC" "$O/plugin/plugin.o"
echo "plugin: $P/plugin/NativeAdrenoMetalPlugin.mm + ${#PLUGIN_PATCHES[@]} patch(es)"

EXTRA_OBJECTS=()
if [ ${#DIRECT_LINK[@]} -gt 0 ]; then
  cp "$DIRECT"/*.inc "$DIRECT/DirectMetal.mm" "$DIRECT/DirectFailureAccounting.hpp" "$DIRECT/DirectFailureAccounting.cpp" "$O/plugin/"
  compile_file "$O/plugin/DirectFailureAccounting.cpp" "$O/plugin/direct-failure-accounting.o" \
    -Wexit-time-destructors -Werror=exit-time-destructors
  EXTRA_OBJECTS+=("$O/plugin/direct-failure-accounting.o")
  python3 "$DIRECT/extract-source-compiler.py" "$U/NativeBridgeMetalFrontend.mm" "$O/plugin/DirectSourceCompiler.inc"
  compile_file "$O/plugin/DirectMetal.mm" "$O/plugin/direct-metal.o" \
    -Wno-protocol -Wno-incomplete-implementation -Wno-objc-protocol-property-synthesis -Wno-objc-protocol-method-implementation
  EXTRA_OBJECTS+=("$O/plugin/direct-metal.o")
  if [ -n "${PIANO_LAYER_SHADER_CACHE:-}" ] && [ -f "$PIANO_LAYER_SHADER_CACHE/DirectScanoutKernels.metallib" ]; then
    cp -p "$PIANO_LAYER_SHADER_CACHE/DirectScanoutKernels.metallib" "$BUNDLE/Contents/Resources/DirectScanoutKernels.metallib"
  else
    (
      cd "$REPO/tooling/metal/direct-a830/present"
      xcrun --sdk macosx metal -std=metal3.1 -mmacosx-version-min=14.0 -fno-fast-math -c \
        DirectScanoutKernels.metal -o "$BUNDLE_STAGE/DirectScanoutKernels.air"
    )
    xcrun --sdk macosx metallib "$BUNDLE_STAGE/DirectScanoutKernels.air" \
      -o "$BUNDLE/Contents/Resources/DirectScanoutKernels.metallib"
    if [ -n "${PIANO_LAYER_SHADER_CACHE:-}" ]; then
      mkdir -p "$PIANO_LAYER_SHADER_CACHE"
      cp -p "$BUNDLE/Contents/Resources/DirectScanoutKernels.metallib" "$PIANO_LAYER_SHADER_CACHE/"
    fi
  fi
fi

if [ "$PURE" = 0 ]; then
# frontend.o: piano-frontend-patch.py + frontend/*.patch (0001..0022) in order
python3 "$P/frontend/piano-frontend-patch.py" "$U/NativeBridgeMetalFrontend.mm" "$O/plugin/frontend.mm.new" 2> "$O/plugin/frontend-patch.log"
FRONTEND_PATCHES=()
for p in "$P"/frontend/*.patch; do [ -f "$p" ] && FRONTEND_PATCHES+=("$p"); done
for p in "${FRONTEND_PATCHES[@]}"; do apply_patch_file "$p" "$O/plugin/frontend.mm.new"; done
# c178 keeps its archival relink. Apply the ABI correction to c179 and
# to the native compute bundle, which uses the c179 bridge overlays.
if [ "$INSTALLED" = 0 ] && { [ "${#DIRECT_LINK[@]}" -gt 0 ] || [ "$RELEASE" != c178 ]; }; then
  apply_patch_file "$REPO/tooling/metal/turnip-a830/frontend/0025-frontend-device-execution-width.patch" "$O/plugin/frontend.mm.new"
  apply_patch_file "$REPO/tooling/metal/turnip-a830/frontend/0028-frontend-device-families.patch" "$O/plugin/frontend.mm.new"
  apply_patch_file "$REPO/tooling/metal/turnip-a830/frontend/0029-frontend-transient-attachments.patch" "$O/plugin/frontend.mm.new"
fi
if [ ${#DIRECT_LINK[@]} -gt 0 ]; then
    if [ "$INSTALLED" = 1 ]; then
      apply_patch_file "$DIRECT/frontend-installed.patch" "$O/plugin/frontend.mm.new"
    else
      apply_patch_file "$DIRECT/frontend.patch" "$O/plugin/frontend.mm.new"
    fi
fi
cmp -s "$O/plugin/frontend.mm.new" "$O/plugin/frontend.mm" || cp "$O/plugin/frontend.mm.new" "$O/plugin/frontend.mm"
rm -f "$O/plugin/frontend.mm.new"
echo "frontend: $U/NativeBridgeMetalFrontend.mm + piano patch + ${#FRONTEND_PATCHES[@]} patch(es)"
if [ "$INSTALLED" = 1 ] && [ "$SANITIZE" != none ]; then
  # UBSan prints the lambda's type with the header's lookup path.
  # Resolve this header beside the staged frontend, where compile_file uses relative paths.
  cp "$P/frontend/NAMRuntimeOptions.h" "$O/plugin/NAMRuntimeOptions.h"
else
  rm -f "$O/plugin/NAMRuntimeOptions.h"
fi
compile_file "$O/plugin/frontend.mm" "$O/plugin/frontend.o"
EXTRA_OBJECTS+=("$O/plugin/frontend.o")
if [ "$INSTALLED" = 1 ]; then
  glcoreir=$REPO/tooling/metal/nam-ssbo-range/host/glcoreir
  compile_file "$glcoreir/GLCoreIRInProcess.mm" "$O/plugin/glcoreir-in-process.o"
  EXTRA_OBJECTS+=("$O/plugin/glcoreir-in-process.o")
  glcc=(xcrun clang++)
  if [ -n "$piano_ccache" ]; then glcc=("$piano_ccache" "${glcc[@]}"); fi
  "${glcc[@]}" -target arm64-apple-macos14.0 -std=c++17 -fobjc-arc -O2 -Wall -Wextra -Werror \
    -I "$P/frontend" -framework Foundation "$glcoreir/nam-gl-compiler.mm" -o "$(dirname "$EXE")/nam-gl-compiler"
fi

# reporter.o: the abort reporter, always linked when present
if [ -f "$P/abort_reporter.mm" ]; then
  compile_file "$P/abort_reporter.mm" "$O/plugin/reporter.o"
  EXTRA_OBJECTS+=("$O/plugin/reporter.o")
fi
fi

# The link, over the new archive, to the FINAL output name (linker-signed identifier clean).
[ ! -e "$EXE" ] || { echo "output already exists: $EXE" >&2; exit 1; }
if ! xcrun ld -arch "$ARCH" -platform_version macos 14.0 27.2 -syslibroot "$SDK" -F "$D/package/NativeSoftMetal/frameworks" \
  -bundle -dead_strip -S -o "$EXE" "$O/plugin/plugin.o" ${EXTRA_OBJECTS[@]+"${EXTRA_OBJECTS[@]}"} \
  ${BRIDGE[@]+"${BRIDGE[@]}"} ${DIRECT_LINK[@]+"${DIRECT_LINK[@]}"} ${SANITIZER_LINK[@]+"${SANITIZER_LINK[@]}"} \
  -framework Foundation -framework Metal -framework IOSurface -framework IOKit -framework CoreFoundation -framework IOGPU \
  -lobjc -lc++ -lSystem -liconv > "$O/plugin/link.log" 2>&1; then
  cat "$O/plugin/link.log" >&2
  exit 1
fi
grep -v "was built for newer" "$O/plugin/link.log" || true
if [ "$PURE" = 0 ]; then echo "$BRIDGE_ID" > "$O/plugin/bridge.src"; fi
echo "linked $EXE"
if [ ${#DIRECT_LINK[@]} -gt 0 ]; then
  cp "$DIRECT/Info.plist" "$BUNDLE/Contents/Info.plist"
  python3 "$REPO/tooling/metal/check-bundle-paths.py" "$BUNDLE" --checkout "$REPO" --checkout "$S"
  python3 "$REPO/tooling/k27/check-gpu-abi-match.py" --built-plugin "$BUNDLE"   # W-232: the linker kept the marker
  codesign --force --sign - --timestamp=none "$BUNDLE"
  codesign --verify --deep --strict "$BUNDLE"
  mv "$BUNDLE" "$FINAL_BUNDLE"
  echo "linked and signed $FINAL_BUNDLE"
fi
