#!/bin/bash
# SPDX-License-Identifier: MIT
# Host check of bundle-build.sh on fake trees: the bundle cases take only the
# caller's own build, make a missing generic_private.metallib inside it, and
# refuse rather than fall back to another worktree's complete build.
set -euo pipefail
here=$(cd "$(dirname "$0")/.." && pwd)
src=$(cd "$here/../../../.." && pwd)
# shellcheck source=SCRIPTDIR/../bundle-build.sh
. "$here/bundle-build.sh"
work=$(mktemp -d "${TMPDIR:-/tmp}/bundle-build-host.XXXXXX")
trap 'rm -rf "$work"' EXIT
fails=0
check() { if [ "$2" = "$3" ]; then echo "PASS: $1"; else echo "FAIL: $1: got '$2' want '$3'"; fails=$((fails + 1)); fi; }

# make_build TREE ARCH [FIXTURE-TO-LEAVE-OUT]
make_build() {
    local build="$1/out/direct-a830/$2" fixture
    mkdir -p "$build/src/piano-direct-a830/render" "$build/src/freedreno/registers/adreno" \
             "$1/out/direct-a830/mesa/include" "$1/tooling/metal/direct-a830/kernels"
    cp "$src/tooling/metal/direct-a830/kernels/generic_private.ll" "$1/tooling/metal/direct-a830/kernels/"
    for fixture in "${bundle_build_fixtures[@]}"; do
        [ "$fixture" = "${3:-}" ] || : > "$build/src/piano-direct-a830/$fixture"
    done
}
select_in() { local status=0; (cd "$work" && bundle_build_select "$1" 2>"$work/err") || status=$?; echo "$status"; }

make_build "$work/foreign" arm64e
make_build "$work/own" arm64e
check "own complete build is selected" "$(bundle_build_select "$work/own")" "$work/own/out/direct-a830/arm64e"

rm -rf "$work/own"; make_build "$work/own" arm64 generic_private.metallib
check "own build lacking generic_private refuses without llvm-as" "$(LLVM_AS=/nonexistent select_in "$work/own")" 1
check "the refusal names the fixture" "$(grep -c 'generic_private.metallib is missing' "$work/err")" 1
check "the foreign build is never printed" "$(LLVM_AS=/nonexistent bundle_build_select "$work/own" 2>/dev/null | grep -c foreign || true)" 0

assembler=${LLVM_AS:-$(command -v llvm-as || ls /opt/homebrew/opt/llvm/bin/llvm-as 2>/dev/null || true)}
if [ -n "$assembler" ]; then
    check "missing generic_private is built in the own build" \
          "$(LLVM_AS=$assembler bundle_build_select "$work/own")" "$work/own/out/direct-a830/arm64"
    check "the built metallib is non-empty" "$([ -s "$work/own/out/direct-a830/arm64/src/piano-direct-a830/generic_private.metallib" ] && echo 1)" 1
else
    echo "SKIP: no llvm-as on this host; the build path is not exercised"
fi

rm -rf "$work/own"; mkdir -p "$work/own"
check "no own build is a skip, not a foreign build" "$(select_in "$work/own")" 2

rm -rf "$work/own"; make_build "$work/own" arm64e gpu_bvh.metallib
check "own build lacking another fixture refuses" "$(select_in "$work/own")" 1
check "the refusal lists it" "$(grep -c 'gpu_bvh.metallib' "$work/err")" 1

check "DIRECT_A830_BUILD without a library refuses" "$(DIRECT_A830_BUILD=$work/own/out select_in "$work/foreign")" 1
check "DIRECT_A830_BUILD complete is taken" \
      "$(DIRECT_A830_BUILD=$work/foreign/out/direct-a830/arm64e bundle_build_select "$work/own")" \
      "$work/foreign/out/direct-a830/arm64e"

if [ "$fails" -ne 0 ]; then echo "bundle-build-host: $fails failed"; exit 1; fi
echo "bundle-build-host: all passed"
