# shellcheck shell=bash
# SPDX-License-Identifier: MIT
# Sourced by test-bundle-host.sh: the direct-a830 build its bundle cases run
# against. Only the caller's own build qualifies (DIRECT_A830_BUILD, else
# ROOT/out/direct-a830/arm64e, else .../arm64), never another worktree's: a
# foreign build runs other code under this tree's test names.
#
#   bundle_build_select ROOT   prints the build; status 1 refuses (with a
#                              line on stderr), status 2 means no build at all

bundle_build_fixtures=(libpiano_a830_direct.dylib render/DirectRenderTests.metallib gb71_compute.metallib
                       generic_private.metallib gpu_bvh.metallib)

# Prints what BUILD lacks for the bundle cases, one item per line.
bundle_build_missing() {
    local build=$1 fixture
    for fixture in "${bundle_build_fixtures[@]}"; do
        [ -f "$build/src/piano-direct-a830/$fixture" ] || echo "src/piano-direct-a830/$fixture"
    done
    [ -d "$(dirname "$build")/mesa/include" ] || echo "../mesa/include"
    [ -d "$build/src/freedreno/registers/adreno" ] || echo "src/freedreno/registers/adreno"
}

# meson declares generic_private.metallib only when its configure step found
# llvm-as. Make it inside BUILD with the same two commands (llvm-as, then
# metallib) from ROOT's kernel source. LLVM_AS picks the assembler; otherwise
# PATH, then Homebrew's llvm.
bundle_build_generic_private() {
    local build=$1 root=$2 dir="$1/src/piano-direct-a830" assembler candidate
    [ -f "$dir/generic_private.metallib" ] && return 0
    if [ -n "${LLVM_AS+set}" ]; then
        assembler=$LLVM_AS
    else
        assembler=$(command -v llvm-as || true)
        for candidate in /opt/homebrew/opt/llvm/bin/llvm-as /usr/local/opt/llvm/bin/llvm-as; do
            [ -n "$assembler" ] && break
            [ -x "$candidate" ] && assembler=$candidate
        done
    fi
    if [ -z "$assembler" ] || [ ! -x "$assembler" ]; then
        echo "FAIL: $dir/generic_private.metallib is missing and no llvm-as was found to build it" \
             "(install llvm or set LLVM_AS; another worktree's build is never used)" >&2
        return 1
    fi
    if ! "$assembler" "$root/tooling/metal/direct-a830/kernels/generic_private.ll" -o "$dir/generic_private.air" ||
       ! xcrun -sdk macosx metallib "$dir/generic_private.air" -o "$dir/generic_private.metallib"; then
        rm -f "$dir/generic_private.air" "$dir/generic_private.metallib"
        echo "FAIL: building $dir/generic_private.metallib with $assembler failed" >&2
        return 1
    fi
}

bundle_build_select() {
    local root=$1 build missing
    local candidates=("$root/out/direct-a830/arm64e" "$root/out/direct-a830/arm64")
    if [ -n "${DIRECT_A830_BUILD:-}" ]; then
        candidates=("$DIRECT_A830_BUILD")
        if [ ! -f "$DIRECT_A830_BUILD/src/piano-direct-a830/libpiano_a830_direct.dylib" ]; then
            echo "FAIL: DIRECT_A830_BUILD has no Direct library: $DIRECT_A830_BUILD" >&2
            return 1
        fi
    fi
    for build in "${candidates[@]}"; do
        [ -f "$build/src/piano-direct-a830/libpiano_a830_direct.dylib" ] || continue
        bundle_build_generic_private "$build" "$root" || return 1
        missing=$(bundle_build_missing "$build")
        if [ -n "$missing" ]; then
            echo "FAIL: $build lacks required Direct bundle fixtures:" $missing >&2
            return 1
        fi
        echo "$build"
        return 0
    done
    return 2
}
