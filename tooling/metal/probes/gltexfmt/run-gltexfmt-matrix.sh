#!/bin/bash
# SPDX-License-Identifier: MIT
# Run every gltexfmt case: each format x nearest/linear x fetch/sample/vfetch x image/sub/pbo/pbo-rect/blit-rect,
# then wr.
# Usage: run-gltexfmt-matrix.sh GLTEXFMT  -> one line per run on stdout without the renderer name (so a Mac's
# output and a tablet's compare with diff), then "gltexfmt-matrix: runs=N ok=N unloadable_lines=N".
# Apple's renderer prints its "... is unloadable ..." line once per process: each run is its own process.
# Host only: GLTEXFMT_INSERT=OUT/direct-answers-proxy.dylib runs each case with the proxy inserted (a shell drops
# an inherited DYLD_INSERT_LIBRARIES, so the script sets it for each run itself).
set -uo pipefail
bin=${1:?usage: run-gltexfmt-matrix.sh GLTEXFMT}
runs=0 ok=0 unloadable=0
err=$(mktemp "${TMPDIR:-/tmp}/gltexfmt-matrix.XXXXXX")
trap 'rm -f "$err"' EXIT
one() {
    local line
    if [ -n "${GLTEXFMT_INSERT:-}" ]; then
        line=$(DYLD_INSERT_LIBRARIES="$GLTEXFMT_INSERT" "$bin" "$@" 2>"$err")
        grep -q '^gltexfmt-proxy: renderer gets' "$err" || { echo "gltexfmt-matrix: the proxy was not loaded" >&2; exit 2; }
    else
        line=$("$bin" "$@" 2>"$err")
    fi
    runs=$((runs + 1))
    case "$line" in *" result=OK "*) ok=$((ok + 1)) ;; esac
    if grep -q 'is unloadable' "$err"; then
        unloadable=$((unloadable + 1))
        line="$line unloadable-line"
    fi
    printf '%s\n' "${line% renderer=*}"
}
for case in $("$bin" --list); do
    for filter in nearest linear; do
        for fetch in fetch sample vfetch; do
            for upload in image sub pbo pbo-rect blit-rect; do
                one "$case" "$filter" "$fetch" "$upload"
            done
        done
    done
done
one wr
echo "gltexfmt-matrix: runs=$runs ok=$ok unloadable_lines=$unloadable"
