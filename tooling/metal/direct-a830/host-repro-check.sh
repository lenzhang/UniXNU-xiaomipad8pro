#!/bin/bash
# SPDX-License-Identifier: MIT
# Host check for Direct dylib build reproducibility across build paths:
# copy this worktree twice to two different paths (APFS clones when
# supported), build only the Direct dylib in each, compare sha256.
# usage: tooling/metal/direct-a830/host-repro-check.sh [--keep]
# Run from a worktree whose out/ is empty or absent (the copies carry it).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../.." && pwd)
head=$(git -C "$root" rev-parse HEAD)
tmpbase=$(mktemp -d "${TMPDIR:-/tmp}/direct-repro.XXXXXXXX")
a="$tmpbase/path-a"
b="$tmpbase/path-b"
echo "== worktree $root at $head"
echo "== copies at $a and $b"
cp -Rc "$root" "$a" 2>/dev/null || cp -R "$root" "$a"
cp -Rc "$root" "$b" 2>/dev/null || cp -R "$root" "$b"

build_copy() {
  local clone=$1
  cd "$clone"
  export ROOT=$PWD O=$PWD/out PATH="/opt/homebrew/opt/llvm@23/bin:/opt/homebrew/bin:$HOME/.cargo/bin:$PATH"
  export DIRECT_A830_TRANSLATOR_GIT="${DIRECT_A830_TRANSLATOR_GIT:-$HOME/scratch/upstream-check/translator.git}"
  export DIRECT_A830_MESA_GIT="${DIRECT_A830_MESA_GIT:-$HOME/scratch/mesa-upstream.git}"
  export PYTHONDONTWRITEBYTECODE=1 PIANO_TEST_NO_REAL_DEVICE=1
  export TOOLCHAINS="${TOOLCHAINS:-com.apple.dt.toolchain.Metal.32023.922.4}"
  export LLVM_AS="${LLVM_AS:-/opt/homebrew/opt/llvm@23/bin/llvm-as}"
  export DEVELOPER_DIR="${DEVELOPER_DIR:-/Applications/Xcode.app/Contents/Developer}"
  mkdir -p "$O/tmp"; export TMPDIR="$O/tmp/"
  DIRECT_A830_ARCH=arm64e bash tooling/metal/direct-a830/build.sh > "$clone/build.log" 2>&1 || {
    echo "build failed in $clone (see $clone/build.log)" >&2; exit 1; }
}

build_copy "$a"
build_copy "$b"
dy_a="$a/out/direct-a830/stage-arm64e/libpiano_a830_direct.dylib"
dy_b="$b/out/direct-a830/stage-arm64e/libpiano_a830_direct.dylib"
ha=$(shasum -a 256 "$dy_a" | cut -d ' ' -f1)
hb=$(shasum -a 256 "$dy_b" | cut -d ' ' -f1)
echo "path-a $ha"
echo "path-b $hb"
rc=0
if [ "$ha" = "$hb" ]; then
  echo "REPRODUCIBLE across build paths"
else
  echo "MISMATCH across build paths"
  rc=1
fi
if [ "${1:-}" = --keep ]; then
  echo "kept: $a $b"
else
  rm -rf "$tmpbase"
fi
exit $rc
