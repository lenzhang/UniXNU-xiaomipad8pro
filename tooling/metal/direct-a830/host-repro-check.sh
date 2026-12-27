#!/bin/bash
# SPDX-License-Identifier: MIT
# Host check for Direct dylib build reproducibility across build paths:
# copy this worktree twice to two different paths (APFS clones when
# supported), build only the Direct dylib in each, compare sha256.
# usage: tooling/metal/direct-a830/host-repro-check.sh [--keep]
# Run from a worktree whose out/ is empty or absent (the copies carry it).
set -euo pipefail
unset "${!GIT_@}"
here=$(cd -P "$(dirname "$0")" && pwd -P)
root=$(cd -P "$here/../../.." && pwd -P)
out_entry=
if [[ -d "$root/out" && ! -L "$root/out" ]]; then
  out_entry=$(find "$root/out" -mindepth 1 -maxdepth 1 -print -quit)
fi
if [[ -L "$root/out" || ( -e "$root/out" && ! -d "$root/out" ) || -n "$out_entry" ]]; then
  echo 'run from a clean worktree (out/ must be empty or absent)' >&2
  exit 1
fi
head=$(git -C "$root" rev-parse HEAD)
tmpbase=$(mktemp -d "${TMPDIR:-/tmp}/direct-repro.XXXXXXXX")
a="$tmpbase/path-a"
b="$tmpbase/path-b"
echo "== worktree $root at $head"
echo "== copies at $a and $b"
cp -Rc "$root" "$a" 2>/dev/null || cp -R "$root" "$a"
cp -Rc "$root" "$b" 2>/dev/null || cp -R "$root" "$b"
if [[ ! -d "$a" || ! -d "$b" || "$a" -ef "$b" ]]; then
  echo 'expected two distinct physical worktree copies' >&2
  exit 1
fi

stage_dylib=out/direct-a830/stage-arm64e/libpiano_a830_direct.dylib
build_copy() {
  local clone=$1
  cd -P "$clone"
  export ROOT=$PWD O=$PWD/out PATH="/opt/homebrew/opt/llvm@23/bin:/opt/homebrew/bin:$HOME/.cargo/bin:$PATH"
  if [[ -z ${DIRECT_A830_TRANSLATOR_GIT+x} && -d "$HOME/scratch/upstream-check/translator.git" ]]; then
    export DIRECT_A830_TRANSLATOR_GIT="$HOME/scratch/upstream-check/translator.git"
  fi
  if [[ -z ${DIRECT_A830_MESA_GIT+x} && -d "$HOME/scratch/mesa-upstream.git" ]]; then
    export DIRECT_A830_MESA_GIT="$HOME/scratch/mesa-upstream.git"
  fi
  export PYTHONDONTWRITEBYTECODE=1 PIANO_TEST_NO_REAL_DEVICE=1
  export TOOLCHAINS="${TOOLCHAINS:-com.apple.dt.toolchain.Metal.32023.922.4}"
  export LLVM_AS="${LLVM_AS:-/opt/homebrew/opt/llvm@23/bin/llvm-as}"
  export DEVELOPER_DIR="${DEVELOPER_DIR:-/Applications/Xcode.app/Contents/Developer}"
  mkdir -p "$O/tmp"
  export TMPDIR="$O/tmp/"
  rm -f "$stage_dylib"
  touch "$O/tmp/build-start"
  DIRECT_A830_ARCH=arm64e DIRECT_A830_SANITIZE=none bash tooling/metal/direct-a830/build.sh > "$clone/build.log" 2>&1 || {
    echo "build failed in $clone (see $clone/build.log)" >&2; exit 1; }
}

build_copy "$a"
build_copy "$b"
for clone in "$a" "$b"; do
  dylib="$clone/$stage_dylib"
  build_start="$clone/out/tmp/build-start"
  # macOS Bash's -nt only compares whole seconds.
  if [[ ! -f "$dylib" || ! -f "$build_start" ||
        -z "$(find -L "$dylib" -newer "$build_start" -print)" ]]; then
    echo "expected a fresh release dylib in $clone" >&2
    exit 1
  fi
done
dy_a="$a/$stage_dylib"
dy_b="$b/$stage_dylib"
if [[ "$dy_a" -ef "$dy_b" ]]; then
  echo 'expected two distinct release dylibs' >&2
  exit 1
fi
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
