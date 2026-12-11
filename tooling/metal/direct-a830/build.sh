#!/bin/bash
# SPDX-License-Identifier: MIT
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../.." && pwd)
out="$root/out/direct-a830"
arch=${DIRECT_A830_ARCH:-arm64e}
sanitize=${DIRECT_A830_SANITIZE:-none}
case "$sanitize" in
  none) build_suffix= ;;
  address) build_suffix=-asan ;;
  *) echo "DIRECT_A830_SANITIZE must be none or address" >&2; exit 2 ;;
esac
case "$arch" in
  arm64|arm64e) ;;
  *) echo "DIRECT_A830_ARCH must be arm64 or arm64e" >&2; exit 2 ;;
esac
case "${1:-}" in
  ""|--test) ;;
  *) echo "usage: $0 [--test]" >&2; exit 2 ;;
esac

# The compiler and XML come from the Mesa revision in tooling/metal/UPSTREAM.
revision=cecc0e96d7193c72356a31abb0cc589e4fc0415e
repo=${DIRECT_A830_MESA_GIT:-"$out/mesa.git"}
mkdir -p "$out"
ensure_mesa_commit() {
  if [ -z "${DIRECT_A830_MESA_GIT:-}" ]; then
    if [ ! -d "$repo" ]; then git init --bare "$repo"; fi
    if ! git --git-dir="$repo" cat-file -e "$revision^{commit}"; then
      git --git-dir="$repo" fetch --depth=1 https://github.com/Droid-VM/mesa.git "$revision"
    fi
  fi
}

mesa="$out/mesa"
if [ ! -f "$mesa/meson.build" ] ||
   [ "$(cat "$out/source-revision" 2>/dev/null || true)" != "$revision" ]; then
  ensure_mesa_commit
  stage=$(mktemp -d "$out/mesa.XXXXXXXX")
  git --git-dir="$repo" archive "$revision" | tar -x -C "$stage"
  if [ -d "$mesa" ]; then rm -rf "$mesa"; fi
  mv "$stage" "$mesa"
  rm -f "$out/patch-id"
  echo "$revision" > "$out/source-revision"
fi

patch_id=$(shasum -a 256 "$here/mesa-build.patch" | cut -d ' ' -f1)
if [ "$(cat "$out/patch-id" 2>/dev/null || true)" != "$patch_id" ]; then
  # Restore the exact inputs before retrying a partial or changed patch.
  ensure_mesa_commit
  git --git-dir="$repo" archive "$revision" meson.build meson.options src/meson.build \
    src/freedreno/ir3/ir3.c src/util/streaming-load-memcpy.c | tar -x -C "$mesa"
  patch -s -f -F 0 -d "$mesa" -p1 < "$here/mesa-build.patch"
  echo "$patch_id" > "$out/patch-id"
fi

stage="$mesa/src/piano-direct-a830"
mkdir -p "$stage/piano"
rsync -r --checksum --delete --exclude=/piano/ "$here/" "$stage/"
# Compile the pinned NIR traversal pass without Turnip's driver headers.
traversal="$stage/piano/tu_nir_lower_ray_query.cc"
sed -e 's|^#include "tu_shader.h"$|#include "rt/ray_query.h"|' \
    -e 's/align_mul = 256, .align_offset = 0/align_mul = AS_RECORD_SIZE, .align_offset = offset/' \
    "$mesa/src/freedreno/vulkan/tu_nir_lower_ray_query.cc" > "$traversal.new"
if cmp -s "$traversal.new" "$traversal"; then rm "$traversal.new"; else mv "$traversal.new" "$traversal"; fi
# Use the in-tree wire ABI, board identity and independent PM4 test decoder.
sources=(
  tooling/metal/turnip-a830/frontend/NativeAdrenoDirectShared.h
  package/PianoA830/adreno830/NativeAdrenoABI.h
  package/PianoA830/board/PianoGpuInputs.h
  package/PianoA830/kits/AdrenoPM4/AdrenoPM4.h
  package/PianoA830/kits/AdrenoPM4/AdrenoPM4.c
)
for source in "${sources[@]}"; do
  cmp -s "$root/$source" "$stage/piano/${source##*/}" ||
    cp "$root/$source" "$stage/piano/"
done

if [ ! -x "$out/venv/bin/meson" ]; then
  python3 -m venv "$out/venv"
  PIP_CACHE_DIR="$out/pip-cache" "$out/venv/bin/pip" install \
    meson==1.12.1 mako==1.4.3 PyYAML==6.0.3 packaging==26.3
fi
export PATH="$out/venv/bin:/opt/homebrew/opt/bison/bin:/opt/homebrew/bin:$PATH"
export PYTHONHASHSEED=0
unset IR3_SHADER_DEBUG IR3_SHADER_OVERRIDE_PATH NIR_DEBUG
unset MESA_SPIRV_DUMP_PATH MESA_SPIRV_READ_PATH MESA_SPIRV_FAIL_DUMP_PATH
if [ "${1:-}" = --test ]; then
  command -v glslangValidator >/dev/null ||
    { echo 'glslangValidator is required for the shader fixtures' >&2; exit 1; }
  command -v spirv-val >/dev/null ||
    { echo 'spirv-val is required for the AIR shader checks' >&2; exit 1; }
fi

# A machine file makes Mesa use the requested subtype even on the arm64 host.
# Build-time generators and shader fixture tools still run on the host.
sdk=$(xcrun --sdk macosx --show-sdk-path)
machine="$out/$arch.ini"
cat > "$machine" <<MESON
[binaries]
c = '$(xcrun --find clang)'
cpp = '$(xcrun --find clang++)'
ar = '$(xcrun --find ar)'
strip = '$(xcrun --find strip)'

[built-in options]
c_args = ['-target', '$arch-apple-macos14.0', '-isysroot', '$sdk']
cpp_args = ['-target', '$arch-apple-macos14.0', '-isysroot', '$sdk']
c_link_args = ['-target', '$arch-apple-macos14.0', '-isysroot', '$sdk']
cpp_link_args = ['-target', '$arch-apple-macos14.0', '-isysroot', '$sdk']
MESON

build="$out/$arch$build_suffix"
# The Rust archive uses the pinned translator toolchain in both modes.
# C and C++ ASan use the matching runtime from the selected Xcode.
"$here/build-air.sh" "$out/air-input" "$arch" \
  "$build/src/piano-direct-a830/libpiano_a830_air.a"
if [ ! -f "$build/build.ninja" ]; then
  meson setup "$build" "$mesa" --native-file "$machine" --wrap-mode=nodownload \
    -Dpiano-direct-a830=true -Dgallium-drivers= -Dvulkan-drivers= -Dvulkan-layers= \
    -Dplatforms= -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false \
    -Dgles1=disabled -Dgles2=disabled -Dllvm=disabled -Dshared-glapi=disabled \
    -Dxmlconfig=disabled -Dshader-cache=disabled -Dvideo-codecs= -Dbuild-tests=false \
    -Dlibunwind=disabled -Dlmsensors=disabled -Dvalgrind=disabled -Dexpat=disabled \
    -Dzstd=disabled -Dspirv-tools=disabled -Dbuildtype=release -Db_sanitize="$sanitize"
fi
ninja -C "$build" -j"${JOBS:-$(sysctl -n hw.ncpu)}" piano-direct-a830
if [ "${1:-}" = --test ]; then
  meson test -C "$build" --suite piano-direct-a830 --print-errorlogs
fi
baseline_flags=()
if [ "$sanitize" = address ]; then
  baseline_flags=(-fsanitize=address -fno-omit-frame-pointer)
fi
xcrun --sdk macosx clang++ -target "$arch-apple-macos14.0" -std=c++20 -O3 -fobjc-arc \
  ${baseline_flags[@]+"${baseline_flags[@]}"} \
  "$here/metal-baseline.mm" "$here/workloads.cpp" -framework Foundation -framework Metal \
  -o "$build/src/piano-direct-a830/piano-metal-baseline"
for binary in libpiano_a830_direct.dylib piano-direct-metal-compute piano-direct-metal-rt piano-metal-baseline; do
  artifact="$build/src/piano-direct-a830/$binary"
  codesign --force --sign - --timestamp=none "$artifact"
  codesign --verify --strict "$artifact"
done

if [ "$sanitize" = none ]; then
  release_stage="$out/stage-arm64e"
  if [ "$arch" = arm64 ]; then release_stage="$release_stage/arm64"; fi
  mkdir -p "$release_stage"
  for file in libpiano_a830_direct.dylib piano-direct-metal-rt intersector.metallib; do
    cp "$build/src/piano-direct-a830/$file" "$release_stage/$file"
  done
  codesign --verify --strict "$release_stage/libpiano_a830_direct.dylib"
  codesign --verify --strict "$release_stage/piano-direct-metal-rt"
fi
