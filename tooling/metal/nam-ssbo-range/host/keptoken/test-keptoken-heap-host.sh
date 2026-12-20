#!/bin/bash
# Host check of source/bridge-inputs/patches/kept-token-mutex-drop-installed.patch (macOS, the tree's pinned toolchain).
#
# usage: test-keptoken-heap-host.sh [LINEAGE_TREE [WORK_DIR [UNIT_FILTER]]]
# Defaults: the build host's documented installed-lineage copy and a fresh temporary work directory.
#
# Two copies of the installed lineage's translator tree (read, never written) take the bound-replay patch, as
# build-installed-lineage.sh applies it, and then: "before" only the patch's last hunk (the test module
# `address::kept_token_heap`, which compiles against either KeptToken), "after" the whole patch. In each,
# the test (ignored in ordinary runs: it reads the process's malloc counts, so it runs alone, `--ignored --exact`)
# makes 200,000 KeptTokens, keeps a token in half of them, releases and drops all, and reads
# malloc_zone_statistics(NULL) size_in_use before and after. Expected: "before" FAILS (the heap grows by one pthread
# mutex box a token, 64 bytes on macOS 27.2: 12.8 MB), "after" PASSES (under 1 MiB). With UNIT_FILTER (for example
# "address texture buffer", words split), both copies then run the runtime's unit tests that match one, and the check
# fails where "after" fails a test "before" passes. The default temporary work directory is cleaned on exit.
# Pass WORK_DIR to keep the copies and logs for inspection. The cargo target dirs are deleted after the tests.
set -uo pipefail

scope=$(cd "$(dirname "$0")/../.." && pwd)
# self-tests.py uses an empty HOME; the passwd entry still locates this user's rustup toolchain and documented tree.
user_home=$(python3 -B -c 'import os, pwd; print(pwd.getpwuid(os.getuid()).pw_dir)')
default_tree=${TREE:-$user_home/scratch/gm-lane/final8d-src/artifacts/translator}
[ -d "$default_tree" ] || default_tree=/private/tmp/shadercache-final8d-artifacts/translator
tree=$(cd "${1:-$default_tree}" && pwd)
if [ -n "${2:-}" ]; then
    work_input=$2
    mkdir -p "$work_input"
else
    work_input=$(mktemp -d "${TMPDIR:-/tmp}/keptoken-heap.XXXXXX") || exit 1
    trap 'rm -rf "$work_input"' EXIT
    trap 'exit 130' INT
    trap 'exit 143' TERM
fi
work=$(cd "$work_input" && pwd)
filter=${3:-}
patches=$scope/source/bridge-inputs/patches
bound=$patches/render-icb-a830-bound-replay-installed.patch
fix=$patches/kept-token-mutex-drop-installed.patch
[ -f "$tree/crates/metal2vulkan-runtime/src/address.rs" ] || { echo "not a translator tree: $tree" >&2; exit 2; }

export PATH="$user_home/.cargo/bin:$HOME/.cargo/bin:/opt/homebrew/opt/llvm/bin:$PATH"
export CARGO_HOME=${CARGO_HOME:-$user_home/.cargo} RUSTUP_HOME=${RUSTUP_HOME:-$user_home/.rustup}
export LLVM_AS=/opt/homebrew/opt/llvm/bin/llvm-as CARGO_NET_OFFLINE=true CARGO_INCREMENTAL=0

apply() { LC_ALL=C /usr/bin/patch -f -s -F 0 -V never -r /dev/null -p1 -d "$1" < "$2"; }

for side in before after; do
    rm -rf "$work/$side" "$work/target-$side"
    cp -Rc "$tree" "$work/$side" || exit 2
    orig=$work/$side/crates/metal2vulkan-runtime/src/render/executions.rs.orig
    [ -f "$orig" ] && mv "$orig" "$orig.held"
    apply "$work/$side" "$bound" || exit 2
    [ -f "$orig.held" ] && mv -f "$orig.held" "$orig"
done
# The test hunk alone: the patch's header and its last hunk.
python3 -B - "$fix" "$work/test-hunk-only.patch" <<'PY'
import sys
text = open(sys.argv[1]).read()
head, *hunks = text.split('\n@@')
open(sys.argv[2], 'w').write(head + '\n@@' + hunks[-1])
PY
apply "$work/before" "$work/test-hunk-only.patch" || exit 2
apply "$work/after" "$fix" || exit 2
rm -f "$work"/{before,after}/crates/metal2vulkan-runtime/src/address.rs.orig
cargo --version

status=0
run() { # side, expected (fail|pass)
    local log=$work/$1.log
    (cd "$work/$1" && rustc --version && CARGO_TARGET_DIR="$work/target-$1" \
        cargo test -q -p metal2vulkan-runtime --lib -- --ignored --exact --test-threads=1 --nocapture \
        address::kept_token_heap::released_tokens_free_their_locks) > "$log" 2>&1
    local rc=$?
    grep -E '^rustc |kept_token_heap:|the heap grew|^test result' "$log"
    if { [ "$2" = fail ] && [ $rc -ne 0 ] && grep -q 'the heap grew' "$log"; } || { [ "$2" = pass ] && [ $rc -eq 0 ]; }; then
        echo "$1: as expected ($2, exit $rc)"
    else
        echo "$1: NOT as expected (wanted $2, exit $rc; $log)"; status=1
    fi
}
run before fail
run after pass
if [ -n "$filter" ]; then
    for side in before after; do
        (cd "$work/$side" && CARGO_TARGET_DIR="$work/target-$side" \
            cargo test -q -p metal2vulkan-runtime --lib -- $filter) > "$work/$side-unit.log" 2>&1
        echo "$side: unit tests matching '$filter' exit $?: $(grep -E '^test result' "$work/$side-unit.log")"
        sed -n 's/^\(.*\) --- FAILED$/\1/p' "$work/$side-unit.log" | sort -u > "$work/$side-unit.failed"
        sed "s/^/  $side failed: /" "$work/$side-unit.failed"
    done
    new=$(comm -13 "$work/before-unit.failed" "$work/after-unit.failed")
    if [ -n "$new" ]; then echo "after fails what before passes: $new"; status=1; else echo "after fails no test before passes"; fi
fi
rm -rf "$work/target-before" "$work/target-after"
exit $status
