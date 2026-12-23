#!/bin/bash
# SPDX-License-Identifier: MIT
# Run every raster row (W-136): each mtlraster mode, then each glprims mode, each in its own process.
# Usage: run-raster-rows.sh DIR   (DIR holds mtlraster, mtlraster.metallib and glprims from build-rasterrows.sh)
# Prints one line per run without the renderer name, so the Mac's output (raster-mac-expected.txt without its
# '#' notes, which name the rows a branch expects to differ on A830) and a tablet's compare with diff, then "raster-rows: runs=N ok=N answer=N wrong=N error=N crashed=N".
# A run that dies prints "<probe> mode=M result=CRASH status=N".
# RASTER_INSERT=DYLIB runs each mode with DYLIB inserted (a shell drops an inherited DYLD_INSERT_LIBRARIES), and
# each run's stderr must match RASTER_INSERT_MARK (an extended regex) or the run stops. Tablet, a not-installed
# driver bundle for the probe only: ci-mps-probe's redirect dylib with PIANO_NAM_REDIRECT_BUNDLE=BUNDLE and
# RASTER_INSERT_MARK='^piano-nam-redirect: '. RASTER_STDERR=FILE appends every run's stderr to FILE.
# Each run gets RASTER_TIMEOUT seconds (default 30; perl's alarm, so a hung GPU wait ends as CRASH status=142).
set -uo pipefail
dir=${1:?usage: run-raster-rows.sh DIR}
runs=0 ok=0 answer=0 wrong=0 error=0 crashed=0
err=$(mktemp "${TMPDIR:-/tmp}/raster-rows.XXXXXX")
trap 'rm -f "$err"' EXIT
one() {
    local probe=$1 mode=$2 line status
    if [ -n "${RASTER_INSERT:-}" ]; then
        # perl is a platform binary: dyld drops DYLD_* from its environment, so perl sets the variable itself.
        line=$(perl -e '$ENV{DYLD_INSERT_LIBRARIES} = shift; alarm shift; exec @ARGV or exit 127' \
            "$RASTER_INSERT" "${RASTER_TIMEOUT:-30}" "$dir/$probe" "$mode" 2>"$err")
        status=$?
        grep -Eq "${RASTER_INSERT_MARK:?RASTER_INSERT_MARK is required with RASTER_INSERT}" "$err" ||
            { echo "raster-rows: $RASTER_INSERT left no mark in $probe $mode" >&2; exit 2; }
    else
        line=$(perl -e 'alarm shift; exec @ARGV or exit 127' "${RASTER_TIMEOUT:-30}" "$dir/$probe" "$mode" 2>"$err")
        status=$?
    fi
    if [ -n "${RASTER_STDERR:-}" ]; then
        { echo "== $probe $mode status=$status"; cat "$err"; } >> "$RASTER_STDERR"
    fi
    runs=$((runs + 1))
    if [ "$status" -gt 2 ] || [ -z "$line" ]; then
        crashed=$((crashed + 1))
        line="$probe mode=$mode result=CRASH status=$status"
    fi
    case "$line" in
        *" result=OK"*) ok=$((ok + 1)) ;;
        *" result=ANSWER"*) answer=$((answer + 1)) ;;
        *" result=WRONG"*) wrong=$((wrong + 1)) ;;
        *" result=ERROR"*) error=$((error + 1)) ;;
    esac
    printf '%s\n' "${line% renderer=*}"
}
for mode in $("$dir/mtlraster" --list); do one mtlraster "$mode"; done
for mode in $("$dir/glprims" --list); do one glprims "$mode"; done
echo "raster-rows: runs=$runs ok=$ok answer=$answer wrong=$wrong error=$error crashed=$crashed"
