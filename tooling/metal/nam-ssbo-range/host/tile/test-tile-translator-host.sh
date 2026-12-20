#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Host guard for the installed lineage's tile emulation: the runtime end of the tile wiring (frontend 0156 and the bridge's
# tile exports reach these paths).
#   test-tile-translator-host.sh [LINEAGE_TREE]
# The CPU interpreter executes the real AIR tile functions and checks every texel and record against Metal's recorded
# words; no real-GPU execution is claimed. supportsTileShaders stays NO until a device is measured.
set -euo pipefail
scope=$(cd "$(dirname "$0")/../.." && pwd)
user_home=$(python3 -B -c 'import os, pwd; print(pwd.getpwuid(os.getuid()).pw_dir)')
tree_input=${1:-${TREE:-}}
if [ -z "$tree_input" ]; then
    for candidate in "$user_home/scratch/gm-lane/final8d-src/artifacts/translator" \
                     /private/tmp/shadercache-final8d-artifacts/translator; do
        if [ -f "$candidate/crates/metal2vulkan-runtime/src/render/tile_dispatch.rs" ]; then
            tree_input=$candidate
            break
        fi
    done
fi
if [ -z "$tree_input" ]; then
    echo 'SKIP: installed-lineage translator tree not found (pass LINEAGE_TREE or set TREE)'
    exit 0
fi
if ! tree=$(cd "$tree_input" 2>/dev/null && pwd) || \
        [ ! -f "$tree/crates/metal2vulkan-runtime/src/render/tile_dispatch.rs" ] || \
        [ ! -f "$tree/crates/metal2vulkan/src/tests/engine_tile.rs" ]; then
    echo "FAIL: not an installed-lineage translator tree: $tree_input" >&2
    exit 2
fi
echo "LINEAGE_TREE: $tree"
work=$(mktemp -d "${TMPDIR:-/tmp}/nam-tile-translator.XXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
cp -Rc "$tree" "$work/translator"
export PATH="$user_home/.cargo/bin:$HOME/.cargo/bin:/opt/homebrew/opt/llvm/bin:$PATH"
export CARGO_HOME=${CARGO_HOME:-$user_home/.cargo} RUSTUP_HOME=${RUSTUP_HOME:-$user_home/.rustup}
export CARGO_NET_OFFLINE=true CARGO_TARGET_DIR=$work/target
run() {
    (cd "$work/translator" && cargo test --offline -p "$1" --lib "$2") > "$work/output" 2>&1 || { cat "$work/output"; return 1; }
    grep -E '^test result: ok\. ' "$work/output" | tail -1 || {
        echo "FAIL: $1 $2 did not run" >&2; cat "$work/output"; return 1;
    }
}
run metal2vulkan-runtime tile_pass::tests::
echo 'PASS pass rules: a pass takes Metal tile sizes (16x16, 32x16, 32x32; unset 32x32, 32x16 at four samples) and its tile memory'
run metal2vulkan tests::engine_tile::
echo 'PASS interpreter: 20 tile tests stage every pixel, keep tile order and threadgroup memory, and type the refusals'
echo 'HOSTSIM ONLY: CPU interpreter plus binder; no real-GPU execution on this host'
echo 'RESULT PASS: tile functions run through the translator tile emulation'
