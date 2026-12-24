#!/bin/bash
# SPDX-License-Identifier: MIT
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../../.." && pwd)
out="$here/out"
mesa_pin=cecc0e96d7193c72356a31abb0cc589e4fc0415e
air_pin=624bab3918de5b978e1101517abca2b4fa426565
toolchain=nightly-2026-11-15
mkdir -p "$out/tmp"
export TMPDIR="$out/tmp"
export PATH="$HOME/.cargo/bin:/opt/homebrew/opt/bison/bin:/opt/homebrew/bin:$PATH"
export MACOSX_DEPLOYMENT_TARGET=14.0
export SDKROOT=$(xcrun --sdk macosx --show-sdk-path)
export PYTHONHASHSEED=0
unset IR3_SHADER_DEBUG IR3_SHADER_OVERRIDE_PATH NIR_DEBUG
unset MESA_SPIRV_DUMP_PATH MESA_SPIRV_READ_PATH MESA_SPIRV_FAIL_DUMP_PATH

stage_source() {
    local name=$1 pin=$2 url=$3 cache=$4 repo dest stage
    dest="$out/$name"
    if [ "$(cat "$out/$name.revision" 2>/dev/null || true)" = "$pin" ] &&
       [ -d "$dest" ]; then
        return
    fi
    repo=${cache:-"$out/$name.git"}
    if [ -z "$cache" ]; then
        if [ ! -d "$repo" ]; then git init --bare "$repo"; fi
        if ! git -C "$repo" cat-file -e "$pin^{commit}"; then
            git -C "$repo" fetch --depth=1 "$url" "$pin"
        fi
    fi
    stage=$(mktemp -d "$out/$name.XXXXXXXX")
    git -C "$repo" archive "$pin" | tar -x -C "$stage"
    if [ "$name" = mesa ]; then
        patch -s -f -F 0 -d "$stage" -p1 < "$here/../mesa-build.patch"
    fi
    rm -rf "$dest"
    mv "$stage" "$dest"
    printf '%s\n' "$pin" > "$out/$name.revision"
}

case "${1:-}" in
    ""|--build-only) ;;
    *) echo "usage: $0 [--build-only]" >&2; exit 2 ;;
esac

stage_source mesa "$mesa_pin" https://github.com/Droid-VM/mesa.git "${DIRECT_A830_MESA_GIT:-}"
stage_source translator "$air_pin" https://github.com/steelbrain/metal2vulkan.git "${DIRECT_A830_TRANSLATOR_GIT:-}"
standalone_patch="$here/../render/standalone-stage.patch"
apply_standalone=(git -C "$out/translator" apply --no-index)
if ! GIT_CEILING_DIRECTORIES="$out" "${apply_standalone[@]}" --reverse --check "$standalone_patch" 2>/dev/null; then
    GIT_CEILING_DIRECTORIES="$out" "${apply_standalone[@]}" "$standalone_patch"
fi
ordered_attachment_patch="$root/tooling/metal/nam-ssbo-range/source/bridge-inputs/patches/translator-framebuffer-raster-order-groups.patch"
apply_ordered_attachments=(git -C "$out/translator" apply --no-index
    --include='crates/metal2vulkan/src/lower/fragment/**')
if ! GIT_CEILING_DIRECTORIES="$out" "${apply_ordered_attachments[@]}" --reverse --check "$ordered_attachment_patch" 2>/dev/null; then
    GIT_CEILING_DIRECTORIES="$out" "${apply_ordered_attachments[@]}" "$ordered_attachment_patch"
fi
readonly_patch="$here/../air/0069-translator-read-only-device-places.patch"
apply_readonly=(git -C "$out/translator" apply --no-index)
if ! GIT_CEILING_DIRECTORIES="$out" "${apply_readonly[@]}" --reverse --check "$readonly_patch" 2>/dev/null; then
    GIT_CEILING_DIRECTORIES="$out" "${apply_readonly[@]}" "$readonly_patch"
fi

source="$out/mesa/src/piano-direct-a830"
mkdir -p "$source/tex" "$source/tiler" "$source/gfx" "$source/render" "$out/air"
rsync --checksum "$here/meson.build" \
    "$root"/package/PianoA830/kits/AdrenoPM4/AdrenoPM4.{c,h} "$here/../compiler.h" "$source/"
rsync --checksum "$here/../tex"/DirectTextureDescriptors.{cpp,hpp} "$here/../tex/DirectFormats.inc" \
    "$here/../tex/FormatCaps.hpp" "$here/../tex/DirectTextureIO.hpp" "$source/tex/"
rsync --checksum "$here/../tiler"/DirectGmemTiler.{hpp,cpp} "$here/../tiler"/{DirectGmemPm4.cpp,GmemPass.hpp} "$source/tiler/"
rsync --checksum "$here"/DirectGraphics* "$here/air.h" "$source/gfx/"
rsync --checksum "$here/../render/DirectRuntimeTrace.hpp" "$here/../render/DirectBrspAblation.h" "$source/render/"
rsync --checksum "$here/air.rs" "$here/../air/"Cargo.{lock,toml} "$out/air/"
rsync --checksum "$here/../air/LibraryCache.rs" "$out/air/"

if [ ! -x "$out/venv/bin/meson" ]; then
    python3 -m venv "$out/venv"
    PIP_CACHE_DIR="$out/pip-cache" "$out/venv/bin/pip" install \
        meson==1.12.1 mako==1.4.3 PyYAML==6.0.3 packaging==26.3
fi
export PATH="$out/venv/bin:$PATH"

xcrun --sdk macosx metal -std=metal3.1 -mmacosx-version-min=14.0 -fno-fast-math \
    -Xclang -verify -c "$here/GraphicsFixtures.metal" -o "$out/GraphicsFixtures.air"
xcrun --sdk macosx metallib "$out/GraphicsFixtures.air" -o "$out/GraphicsFixtures.metallib"

for arch in ${GFX_ARCHES:-arm64 arm64e}; do
    case "$arch" in arm64|arm64e) ;; *) exit 2 ;; esac
    machine="$out/$arch.ini"
    cat > "$machine" <<MESON
[binaries]
c = '$(xcrun --find clang)'
cpp = '$(xcrun --find clang++)'
ar = '$(xcrun --find ar)'
strip = '$(xcrun --find strip)'

[built-in options]
c_args = ['-target', '$arch-apple-macos14.0', '-isysroot', '$SDKROOT']
cpp_args = ['-target', '$arch-apple-macos14.0', '-isysroot', '$SDKROOT']
c_link_args = ['-target', '$arch-apple-macos14.0', '-isysroot', '$SDKROOT']
cpp_link_args = ['-target', '$arch-apple-macos14.0', '-isysroot', '$SDKROOT']
MESON

    target=aarch64-apple-darwin
    spec=$target
    args=()
    rustflags=("--remap-path-prefix=$out=/piano-direct-gfx")
    if [ "$arch" = arm64e ]; then
        target=arm64e-apple-darwin
        spec="$here/../../c179/bridge-inputs/$target.json"
        args=(-Zbuild-std=std,panic_unwind -Zjson-target-spec)
        rustflags+=(-Zpointer-authentication=-init-fini)
    fi
    flags=$(printf '%s\x1f' "${rustflags[@]}")
    rust_target="$out/rust-$arch"
    CARGO_TARGET_DIR="$rust_target" CARGO_ENCODED_RUSTFLAGS=${flags%$'\x1f'} \
        cargo "+$toolchain" build --locked --release --manifest-path "$out/air/Cargo.toml" \
        ${args[@]+"${args[@]}"} --target "$spec"

    archive="$rust_target/$target/release/libpiano_a830_air.a"
    rsync --checksum "$archive" "$source/libpiano_a830_air-$arch.a"
    for config in ${GFX_CONFIGS:-release asan-ubsan}; do
        buildtype=release
        case "$config" in
            release) sanitize=none ;;
            asan) sanitize=address ;;
            asan-ubsan) sanitize=address,undefined ;;
            debug) sanitize=none; buildtype=debug ;;
            *) echo "unknown graphics build configuration: $config" >&2; exit 2 ;;
        esac
        build="$out/$arch-$config"
        artifact="$build/src/piano-direct-a830"
        mkdir -p "$artifact"
        instrumentation=()
        if [ "$sanitize" != none ]; then instrumentation=(-Db_lundef=false -Db_sanitize="$sanitize"); fi
        if [ ! -f "$build/build.ninja" ]; then
            meson setup "$build" "$out/mesa" --native-file "$machine" --wrap-mode=nodownload \
                -Dpiano-direct-a830=true -Dgallium-drivers= -Dvulkan-drivers= -Dvulkan-layers= \
                -Dplatforms= -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false \
                -Dgles1=disabled -Dgles2=disabled -Dllvm=disabled -Dshared-glapi=disabled \
                -Dxmlconfig=disabled -Dshader-cache=disabled -Dvideo-codecs= -Dbuild-tests=false \
                -Dlibunwind=disabled -Dlmsensors=disabled -Dvalgrind=disabled -Dexpat=disabled \
                -Dzstd=disabled -Dspirv-tools=disabled -Dbuildtype="$buildtype" ${instrumentation[@]+"${instrumentation[@]}"}
        fi
        ninja -C "$build" -j"${JOBS:-$(sysctl -n hw.ncpu)}" src/piano-direct-a830/direct-graphics-tests
        for file in "$artifact/libpiano_a830_gfx.dylib" "$artifact/direct-graphics-tests"; do
            codesign --force --sign - --timestamp=none "$file"
            codesign --verify --strict "$file"
            [ "$(xcrun lipo -archs "$file")" = "$arch" ]
            xcrun otool -L "$file" > "$file.linkage.txt"
            if rg -i 'vulkan|moltenvk|turnip|/Metal\.framework/' "$file.linkage.txt"; then
                exit 1
            fi
        done
        echo "$arch $config: no Vulkan dylib linkage"
        binary="$artifact/direct-graphics-tests"
        if [ "${1:-}" != --build-only ]; then
            echo "$arch $config"
            ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=0:halt_on_error=1} \
            UBSAN_OPTIONS=${UBSAN_OPTIONS:-halt_on_error=1:print_stacktrace=1} \
                "$binary" "$out/GraphicsFixtures.metallib" "$out/GraphicsFixtures.air"
        fi
    done
done
