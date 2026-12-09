#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Host guard of the three gl-frontend-abi-*-installed.patch files over the installed translator lineage.
#
#   test-gl-frontend-abi-host.sh [LINEAGE_TREE]
#
# Apple's OpenGL front end (macOS 27.3) writes AIR the lineage's ABI decoder refused, so every WebRender program of
# Firefox and every CGL client's linked program fell back to the CVM software path: a linked program's
# `air.language_version` "OpenGL Program", a merged `air.compile_options` list that repeats options and states fast
# math disabled then enabled, and `air.flat` followed by a sampling key on a fragment input. Known-positive: the tests
# patch alone (old decoder) FAILS its new checks; with the two code patches the abi suite PASSES.
set -euo pipefail
scope=$(cd "$(dirname "$0")/../.." && pwd)
user_home=$(python3 -B -c 'import os, pwd; print(pwd.getpwuid(os.getuid()).pw_dir)')
tree_input=${1:-${TREE:-}}
if [ -z "$tree_input" ]; then
    for candidate in "$user_home/scratch/gm-lane/final8d-src/artifacts/translator" \
                     /private/tmp/shadercache-final8d-artifacts/translator; do
        [ -f "$candidate/crates/metal2vulkan-air/src/abi/mod.rs" ] && { tree_input=$candidate; break; }
    done
fi
[ -n "$tree_input" ] || { echo 'SKIP: installed-lineage translator tree not found (pass LINEAGE_TREE or set TREE)'; exit 0; }
tree=$(cd "$tree_input" && pwd)
P=$scope/source/bridge-inputs/patches
work=$(mktemp -d /tmp/gl-frontend-abi.XXXXXX); trap 'rm -rf "$work"' EXIT
export CARGO_HOME=${CARGO_HOME:-$user_home/.cargo} RUSTUP_HOME=${RUSTUP_HOME:-$user_home/.rustup}
export PATH="$user_home/.cargo/bin:$PATH" CARGO_NET_OFFLINE=true CARGO_TARGET_DIR=$work/target
apply() { LC_ALL=C /usr/bin/patch -f -s -F 0 -V never -r /dev/null -p1 -d "$1" < "$2"; }
run() { (cd "$1" && cargo test --offline -q -p metal2vulkan-air --lib abi::tests 2>&1) | grep -E '^test result|FAILED|panicked' || true; }
cp -Rc "$tree" "$work/before"; apply "$work/before" "$P/gl-frontend-abi-tests-installed.patch"
before=$(run "$work/before")
grep -q 'test result: FAILED' <<<"$before" \
    || { echo "FAIL: the tests patch alone did not fail on the old decoder"; echo "$before"; exit 1; }
echo "KNOWN-POSITIVE old decoder + new tests: $(grep 'test result' <<<"$before")"
rm -rf "$work/before"
cp -Rc "$tree" "$work/after"
for p in module flat tests; do apply "$work/after" "$P/gl-frontend-abi-$p-installed.patch"; done
after=$(run "$work/after")
grep -q 'test result: ok' <<<"$after" || { echo "FAIL: abi suite with the patches"; echo "$after"; exit 1; }
echo "PASS abi suite with the gl-frontend patches: $(grep 'test result' <<<"$after")"
echo "RESULT PASS"
