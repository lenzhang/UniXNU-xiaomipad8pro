#!/bin/bash
# SPDX-License-Identifier: MIT
# Run every fragment row (W-136): each mtlfrag mode in its own process, once per render mode the Direct
# driver can be told (PIANO_DIRECT_RENDER_MODE unset, gmem, sysmem; a multisample mode skips sysmem, which
# cannot serve it). Other drivers ignore the variable, so the Mac prints each line three times.
# Usage: run-frag-rows.sh DIR   (DIR holds mtlfrag and mtlfrag.metallib from build-fragrows.sh)
# Prints "rm=R " and the probe's line for each run, so the Mac's output (frag-mac-expected.txt) and a tablet's
# compare with diff, then "frag-rows: runs=N lines=N ok=N answer=N wrong=N error=N crashed=N".
# A run that dies prints "rm=R mtlfrag mode=M result=CRASH status=N".
# FRAG_INSERT=DYLIB runs each mode with DYLIB inserted (a shell drops an inherited DYLD_INSERT_LIBRARIES), and
# each run's stderr must match FRAG_INSERT_MARK (an extended regex) or the run stops. Tablet, a not-installed
# driver bundle for the probe only: ci-mps-probe's redirect dylib with PIANO_NAM_REDIRECT_BUNDLE=BUNDLE and
# FRAG_INSERT_MARK='^piano-nam-redirect: '. FRAG_STDERR=FILE appends every run's stderr to FILE.
# FRAG_MODES='M1 M2 ...' runs only those modes.
# Each run gets FRAG_TIMEOUT seconds (default 30; perl's alarm, so a hung GPU wait ends as CRASH status=142).
set -uo pipefail
dir=${1:?usage: run-frag-rows.sh DIR}
runs=0 lines=0 ok=0 answer=0 wrong=0 error=0 crashed=0
err=$(mktemp "${TMPDIR:-/tmp}/frag-rows.XXXXXX")
trap 'rm -f "$err"' EXIT
gmem_only=" $("$dir/mtlfrag" --gmem-only | tr '\n' ' ') "
one() {
    local mode=$1 rm=$2 out status line
    local -a env=()
    [ "$rm" != auto ] && env=(PIANO_DIRECT_RENDER_MODE="$rm")
    if [ -n "${FRAG_INSERT:-}" ]; then
        # perl is a platform binary: dyld drops DYLD_* from its environment, so perl sets the variable itself.
        out=$(env ${env[@]+"${env[@]}"} perl -e '$ENV{DYLD_INSERT_LIBRARIES} = shift; alarm shift; exec @ARGV or exit 127' \
            "$FRAG_INSERT" "${FRAG_TIMEOUT:-30}" "$dir/mtlfrag" "$mode" 2>"$err")
        status=$?
        grep -Eq "${FRAG_INSERT_MARK:?FRAG_INSERT_MARK is required with FRAG_INSERT}" "$err" ||
            { echo "frag-rows: $FRAG_INSERT left no mark in $mode rm=$rm" >&2; exit 2; }
    else
        out=$(env ${env[@]+"${env[@]}"} perl -e 'alarm shift; exec @ARGV or exit 127' "${FRAG_TIMEOUT:-30}" \
            "$dir/mtlfrag" "$mode" 2>"$err")
        status=$?
    fi
    if [ -n "${FRAG_STDERR:-}" ]; then
        { echo "== $mode rm=$rm status=$status"; cat "$err"; } >> "$FRAG_STDERR"
    fi
    runs=$((runs + 1))
    if [ "$status" -gt 2 ] || [ -z "$out" ]; then
        crashed=$((crashed + 1))
        out="mtlfrag mode=$mode result=CRASH status=$status"
    fi
    while IFS= read -r line; do
        lines=$((lines + 1))
        case "$line" in
            *" result=OK"*) ok=$((ok + 1)) ;;
            *" result=ANSWER"*) answer=$((answer + 1)) ;;
            *" result=WRONG"*) wrong=$((wrong + 1)) ;;
            *" result=ERROR"*) error=$((error + 1)) ;;
        esac
        printf 'rm=%s %s\n' "$rm" "$line"
    done <<< "$out"
}
for mode in ${FRAG_MODES:-$("$dir/mtlfrag" --list)}; do
    for rm in auto gmem sysmem; do
        [ "$rm" = sysmem ] && [[ "$gmem_only" == *" $mode "* ]] && continue
        one "$mode" "$rm"
    done
done
echo "frag-rows: runs=$runs lines=$lines ok=$ok answer=$answer wrong=$wrong error=$error crashed=$crashed"
