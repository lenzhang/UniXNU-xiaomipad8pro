#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Known-positive host guard for reflection of metal::rasterization_rate_map_data.
#   test-reflection-rate-map-host.sh [LINEAGE_TREE]
# Defaults: TREE, then the build host's documented installed-lineage copies (the same
# resolution as test-keptoken-heap-host.sh). Without one, print SKIP and exit 0.
# The test patch alone must fail on the installed lineage with Unsupported(Reflection).
# Once reflection-rate-map-installed.patch exists, the same test must pass after it.
set -euo pipefail
scope=$(cd "$(dirname "$0")/../.." && pwd)
# self-tests.py uses an empty HOME; the passwd entry still locates rustup and the documented tree.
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
patches=$scope/source/bridge-inputs/patches
work=$(mktemp -d "${TMPDIR:-/tmp}/nam-reflection-rate-map.XXXXXX")
trap 'rm -rf "$work"' EXIT
cp -Rc "$tree" "$work/translator"
export PATH="$user_home/.cargo/bin:$HOME/.cargo/bin:/opt/homebrew/opt/llvm/bin:$PATH"
export CARGO_HOME=${CARGO_HOME:-$user_home/.cargo} RUSTUP_HOME=${RUSTUP_HOME:-$user_home/.rustup}
export CARGO_NET_OFFLINE=true CARGO_TARGET_DIR=$work/target
apply() { LC_ALL=C /usr/bin/patch -f -s -F 0 -V never -r /dev/null -p1 -d "$work/translator" < "$1"; }
run() {
    set +e
    (cd "$work/translator" && cargo test --offline -p metal2vulkan --lib \
        reflection::tests::vertex_reflection_includes_the_rasterization_rate_map -- --exact) \
        > "$work/output" 2>&1
    rc=$?
    set -e
    return "$rc"
}
apply "$patches/reflection-rate-map-tests-installed.patch"
if run; then
    echo 'FAIL: base accepted the rate-map guard; the known-positive is gone'
    exit 1
fi
grep -E 'Unsupported.*Reflection|feature: Reflection|vertex reflection refused' "$work/output" | tail -4 || {
    echo 'FAIL: the base refusal is not Unsupported(Reflection)'; cat "$work/output"; exit 1;
}
echo 'FAIL-BEFORE: vertex reflection refused: Unsupported(Reflection), as expected'
code=$patches/reflection-rate-map-installed.patch
if [ ! -f "$code" ]; then
    echo 'RESULT FAIL: reflection-rate-map-installed.patch is absent'
    exit 1
fi
apply "$code"
if ! run; then
    echo 'FAIL: rate-map reflection after the patch'; cat "$work/output"; exit 1
fi
grep -E '^test result: ok\.' "$work/output" | tail -1
printf 'PASS-AFTER: full vertex reflection, rate-map buffer index 10, read-only opaque struct\n'
echo 'RESULT PASS'
