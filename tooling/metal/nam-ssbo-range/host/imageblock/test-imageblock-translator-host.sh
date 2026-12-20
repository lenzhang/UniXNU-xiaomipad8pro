#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Host guard for the installed lineage's existing explicit-imageblock implementation.
#   test-imageblock-translator-host.sh [LINEAGE_TREE]
# The CPU interpreter executes the real AIR imageblock/neighbour kernel; no real-GPU execution
# is claimed. The binder asserts the specialized extent and its shared-memory charge.
set -euo pipefail
scope=$(cd "$(dirname "$0")/../.." && pwd)
user_home=$(python3 -B -c 'import os, pwd; print(pwd.getpwuid(os.getuid()).pw_dir)')
tree_input=${1:-${TREE:-}}
if [ -z "$tree_input" ]; then
    for candidate in "$user_home/scratch/gm-lane/final8d-src/artifacts/translator" \
                     /private/tmp/shadercache-final8d-artifacts/translator; do
        if [ -f "$candidate/crates/metal2vulkan-runtime/src/render/executions.rs" ]; then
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
        [ ! -f "$tree/crates/metal2vulkan-runtime/src/render/executions.rs" ]; then
    echo "FAIL: not an installed-lineage translator tree: $tree_input" >&2
    exit 2
fi
echo "LINEAGE_TREE: $tree"
compute=$tree/crates/metal2vulkan-runtime/src/compute.rs
grep -F 'imageblock: ImageblockSize::new(1, 1),' "$compute" >/dev/null || {
    echo 'FAIL: the compute encoder no longer defaults its imageblock to 1x1' >&2; exit 1;
}
grep -F 'ComputeCall::ImageblockSize(width, height)' "$compute" >/dev/null || {
    echo 'FAIL: the runtime no longer records the imageblock call' >&2; exit 1;
}
work=$(mktemp -d "${TMPDIR:-/tmp}/nam-compute-imageblock-translator.XXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
cp -Rc "$tree" "$work/translator"
export PATH="$user_home/.cargo/bin:$HOME/.cargo/bin:/opt/homebrew/opt/llvm/bin:$PATH"
export CARGO_HOME=${CARGO_HOME:-$user_home/.cargo} RUSTUP_HOME=${RUSTUP_HOME:-$user_home/.rustup}
export CARGO_NET_OFFLINE=true CARGO_TARGET_DIR=$work/target
LC_ALL=C /usr/bin/patch -f -s -F 0 -V never -r /dev/null -p1 -d "$work/translator" \
    < "$scope/host/imageblock/compute-imageblock-dispatch-tests.patch"
run() {
    (cd "$work/translator" && cargo test --offline -p "$1" --lib "$2" -- --exact --nocapture) \
        > "$work/output" 2>&1 || { cat "$work/output"; return 1; }
    grep -E '^test result: ok\. 1 passed;' "$work/output" | tail -1 || {
        echo "FAIL: $1 $2 did not run exactly one test" >&2; cat "$work/output"; return 1;
    }
}
run metal2vulkan-runtime tests::compute_imageblock_guard::set_imageblock_size_follows_metal_rules
echo 'PASS runtime rules: 32x32, 16x32, 0x5->1x1, non-power-of-two roundup and Invalid refusal'
run metal2vulkan tests::engine_imageblock::compute_dispatch_specializes_set_imageblock_and_defaults_to_one_cell
grep -E 'set_imageblock_size\(32,32\) neighbour reference PASS|32x32-threadgroup dispatch extent (1x1|32x32)' "$work/output" | tail -9
echo 'BEFORE setter call: the same 32x32-threadgroup dispatch specializes its default extent 1x1'
echo 'AFTER set_imageblock_size(32,32): 32x32 threadgroups, neighbour read-back reference PASS'
run metal2vulkan tests::engine_imageblock::the_binder_specializes_and_charges_the_imageblock
echo 'PASS binder: specialized extent and imageblock bytes charged to maxComputeSharedMemorySize'
echo 'HOSTSIM ONLY: CPU interpreter plus binder; no real-GPU execution on this host'
echo 'RESULT PASS: explicit imageblock dispatch and default 1x1'
