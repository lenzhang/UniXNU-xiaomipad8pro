#!/bin/bash
# SPDX-License-Identifier: MIT
# Run every texture / vertex row (W-136): each mtltexvtx mode in its own process.
# Usage: run-texvtx-rows.sh DIR   (DIR holds mtltexvtx and mtltexvtx.metallib from build-texvtxrows.sh)
# Prints one line per run, so the Mac's output (texvtx-mac-expected.txt) and a tablet's compare with diff,
# then "texvtx-rows: runs=N ok=N answer=N wrong=N error=N crashed=N". A run that dies prints
# "mtltexvtx mode=M result=CRASH status=N".
# TEXVTX_INSERT=DYLIB runs each mode with DYLIB inserted (a shell drops an inherited DYLD_INSERT_LIBRARIES), and
# each run's stderr must match TEXVTX_INSERT_MARK (an extended regex) or the run stops. Tablet, a not-installed
# driver bundle for the probe only: ci-mps-probe's redirect dylib with PIANO_NAM_REDIRECT_BUNDLE=BUNDLE and
# TEXVTX_INSERT_MARK='^piano-nam-redirect: '. TEXVTX_STDERR=FILE appends every run's stderr to FILE.
# Each run gets TEXVTX_TIMEOUT seconds (default 30; perl's alarm, so a hung GPU wait ends as CRASH status=142).
set -uo pipefail
dir=${1:?usage: run-texvtx-rows.sh DIR}
runs=0 ok=0 answer=0 wrong=0 error=0 crashed=0
err=$(mktemp "${TMPDIR:-/tmp}/texvtx-rows.XXXXXX")
trap 'rm -f "$err"' EXIT
one() {
    local mode=$1 line status
    if [ -n "${TEXVTX_INSERT:-}" ]; then
        # perl is a platform binary: dyld drops DYLD_* from its environment, so perl sets the variable itself.
        line=$(perl -e '$ENV{DYLD_INSERT_LIBRARIES} = shift; alarm shift; exec @ARGV or exit 127' \
            "$TEXVTX_INSERT" "${TEXVTX_TIMEOUT:-30}" "$dir/mtltexvtx" "$mode" 2>"$err")
        status=$?
        grep -Eq "${TEXVTX_INSERT_MARK:?TEXVTX_INSERT_MARK is required with TEXVTX_INSERT}" "$err" ||
            { echo "texvtx-rows: $TEXVTX_INSERT left no mark in $mode" >&2; exit 2; }
    else
        line=$(perl -e 'alarm shift; exec @ARGV or exit 127' "${TEXVTX_TIMEOUT:-30}" "$dir/mtltexvtx" "$mode" \
            2>"$err")
        status=$?
    fi
    if [ -n "${TEXVTX_STDERR:-}" ]; then
        { echo "== mtltexvtx $mode status=$status"; cat "$err"; } >> "$TEXVTX_STDERR"
    fi
    runs=$((runs + 1))
    if [ "$status" -gt 2 ] || [ -z "$line" ]; then
        crashed=$((crashed + 1))
        line="mtltexvtx mode=$mode result=CRASH status=$status"
    fi
    case "$line" in
        *" result=OK"*) ok=$((ok + 1)) ;;
        *" result=ANSWER"*) answer=$((answer + 1)) ;;
        *" result=WRONG"*) wrong=$((wrong + 1)) ;;
        *" result=ERROR"*) error=$((error + 1)) ;;
    esac
    printf '%s\n' "$line"
}
# TEXVTX_MODES="m1 m2 ..." runs those modes only (default: every mode of --list).
for mode in ${TEXVTX_MODES:-$("$dir/mtltexvtx" --list)}; do one "$mode"; done
echo "texvtx-rows: runs=$runs ok=$ok answer=$answer wrong=$wrong error=$error crashed=$crashed"
