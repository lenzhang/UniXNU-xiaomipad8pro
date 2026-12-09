#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Known-positive host guard for reflection of metal::rasterization_rate_map_data.
#   test-reflection-rate-map-host.sh LINEAGE_TREE
# The test patch alone must fail on the installed lineage with Unsupported(Reflection).
# Once reflection-rate-map-installed.patch exists, the same test must pass after it.
set -euo pipefail
scope=$(cd "$(dirname "$0")/../.." && pwd)
tree=$(cd "${1:?usage: test-reflection-rate-map-host.sh LINEAGE_TREE}" && pwd)
patches=$scope/source/bridge-inputs/patches
work=$(mktemp -d /tmp/nam-reflection-rate-map.XXXXXX)
trap 'rm -rf "$work"' EXIT
cp -Rc "$tree" "$work/translator"
export PATH="$HOME/.cargo/bin:/opt/homebrew/opt/llvm/bin:$PATH"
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
