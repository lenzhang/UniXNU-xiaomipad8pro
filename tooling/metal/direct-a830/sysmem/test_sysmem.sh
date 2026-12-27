#!/bin/bash
# SPDX-License-Identifier: MIT
set -euo pipefail
unset "${!GIT_@}"

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../../.." && pwd)
build=$(mktemp -d "$here/.test.XXXXXXXX")
trap 'rm -rf "$build"' EXIT
mkdir "$build/mesa" "$build/regs" "$build/tmp"
export TMPDIR="$build/tmp"

# Same Mesa pin as the tiler. Generate only the register headers and compile
# the host-only pieces, without building Turnip or touching the device.
revision=cecc0e96d7193c72356a31abb0cc589e4fc0415e
repo=${DIRECT_A830_MESA_GIT:-"$root/out/direct-a830/mesa.git"}
if [[ -z ${DIRECT_A830_MESA_GIT:-} ]] && ! git --git-dir="$repo" cat-file -e "$revision^{commit}" 2>/dev/null; then
    repo="$(dirname "$root")/direct-a830-caches/mesa.git"
    if ! git --git-dir="$repo" cat-file -e "$revision^{commit}" 2>/dev/null; then
        repo="$build/mesa.git"
        git init --bare --quiet "$repo"
        git --git-dir="$repo" fetch --quiet --depth=1 https://github.com/Droid-VM/mesa.git "$revision"
    fi
fi
git --git-dir="$repo" archive "$revision" src/freedreno/registers src/freedreno/common src/util src/c11 include |
    tar -xf - -C "$build/mesa"
mesa="$build/mesa"
rnn="$mesa/src/freedreno/registers"
generate() {
    python3 "$rnn/gen_header.py" --rnn "$rnn" --xml "$rnn/adreno/$1.xml" "$2" > "$build/regs/$3"
}
for name in adreno_pm4 adreno_common a6xx_enums a7xx_enums a8xx_enums     a6xx_perfcntrs a7xx_perfcntrs a8xx_perfcntrs a6xx_descriptors a8xx_descriptors a6xx; do
    generate "$name" c-defines "$name.xml.h"
done
generate a6xx c-pack-structs a6xx-pack.xml.h

cc=$(xcrun --find clang)
cxx=$(xcrun --find clang++)
sdk=$(xcrun --sdk macosx --show-sdk-path)
validator="$root/package/PianoA830/kits/AdrenoPM4"
sources=(
    "$here/DirectSysmemPass.cpp"
    "$here/DirectSysmemTests.cpp"
    "$here/../tiler/DirectGmemTiler.cpp"
    "$here/../tiler/DirectGmemPm4.cpp"
    "$here/../tex/DirectTextureDescriptors.cpp"
)
export ASAN_OPTIONS=detect_leaks=0:halt_on_error=1
export UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1

for cpu in arm64 arm64e; do
    for mode in release asan ubsan asan-ubsan; do
        case "$mode" in
          release) flags=(-O3 -DNDEBUG) ;;
          asan) flags=(-O1 -g -fno-omit-frame-pointer -fsanitize=address) ;;
          ubsan) flags=(-O1 -g -fno-omit-frame-pointer -fsanitize=undefined) ;;
          asan-ubsan) flags=(-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined) ;;
        esac
        target=(-arch "$cpu" -mmacosx-version-min=14.0 -isysroot "$sdk")
        "$cc" "${target[@]}" "${flags[@]}" -std=c11 -Wall -Wextra -Werror \
            -c "$validator/AdrenoPM4.c" -o "$build/AdrenoPM4.o"
        "$cxx" "${target[@]}" "${flags[@]}" -std=c++20 -Wall -Wextra -Werror \
            -Wno-missing-field-initializers -DHAVE_STRUCT_TIMESPEC -DHAVE_TIMESPEC_GET -DHAVE_PTHREAD \
            -isystem "$build/regs" -isystem "$mesa/src/freedreno/common" \
            -isystem "$mesa/src" -isystem "$mesa/include" -I "$validator" \
            "${sources[@]}" "$build/AdrenoPM4.o" -o "$build/test_sysmem"
        test "$(xcrun lipo -archs "$build/test_sysmem")" = "$cpu"
        codesign --force --sign - --timestamp=none "$build/test_sysmem" 2>/dev/null
        printf '%s %s: ' "$cpu" "$mode"
        "$build/test_sysmem"
    done
done
