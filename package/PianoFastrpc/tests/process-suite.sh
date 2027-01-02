#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# process-suite.sh: builds tests/process_host.cpp (the clients' DSP processes against a fake DSP on threads) and runs it.
# The cases wait more than they compute, so groups of them run at the same time, each in a process of its own.
#   usage: tests/process-suite.sh OUTPUT-DIRECTORY [COMPILER-FLAG...]      e.g. -Werror, -fsanitize=thread
#   environment: CC/CXX (default cc/c++), CASES="NAME..." runs only these cases, in one process,
#                PF_CDSP_DIR (default: the PianoCdsp directory beside this package)
# Exit 0: every group ended with 0 failures and no sanitizer finding. 1: a test failed. 2: it does not build.
set -uo pipefail
P=$(cd "$(dirname "$0")/.." && pwd)
T=$1; shift
C=${PF_CDSP_DIR:-$P/../PianoCdsp}
mkdir -p "$T" || exit 2
jobs=()
for f in Plan Wire Pool Files; do
    "${CC:-cc}" -std=c11 -O1 -g -Wall -Wextra "$@" -I "$P" -c "$P/PianoFastrpc$f.c" -o "$T/$f.o" & jobs+=($!)
done
"${CXX:-c++}" -std=c++20 -O1 -g -Wall -Wextra "$@" -I "$P" -I "$C" -c "$P/tests/process_host.cpp" -o "$T/host.o" & jobs+=($!)
for j in "${jobs[@]}"; do wait "$j" || exit 2; done
"${CXX:-c++}" "$@" "$T"/{Plan,Wire,Pool,Files,host}.o -o "$T/process_host" || exit 2

groups=("lifecycle capabilities buffers allocFlags importBuffers readImports readImportEnds sharedImports lateFence together deaths directCopies pendingMap transportGraph" "cycles largeBufferMaps" "frozenRun replaced unconfirmed wedged"
        "lateCreate lateAnswers fullTable lateNotice restarts restartBeforeSend noAddress unconfirmedMemory" "shortages" "storm"
        "manyQueries busyTable ownCalls siege" "wireShape fullDriver unsent sameId oldLibrary")
[ -n "${CASES:-}" ] && groups=("$CASES")
limit=${PF_SUITE_JOBS:-}
if ! [[ $limit =~ ^[1-9][0-9]*$ ]]; then
    limit=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 1)
    [[ $limit =~ ^[1-9][0-9]*$ ]] || limit=1
    if [[ ${SELFTEST_SUBJOB_LIMIT:-} =~ ^[1-9][0-9]*$ ]] && (( SELFTEST_SUBJOB_LIMIT < limit )); then
        limit=$SELFTEST_SUBJOB_LIMIT
    fi
fi
(( limit > ${#groups[@]} )) && limit=${#groups[@]}
jobs=()
for i in "${!groups[@]}"; do
    while (( $(jobs -pr | wc -l) >= limit )); do sleep 0.05; done
    # Record exit status directly: Bash 3.2 can forget a reaped background PID before the final wait loop.
    # shellcheck disable=SC2086 # the case names are separate arguments
    ( timeout 180 "$T/process_host" ${groups[$i]}; echo $? > "$T/group.$i.rc" ) > "$T/group.$i.log" 2>&1 & jobs+=($!)
done
bad=0 total=0
for i in "${!groups[@]}"; do
    log=$T/group.$i.log
    wait "${jobs[$i]}" 2>/dev/null || true
    rc=$(cat "$T/group.$i.rc" 2>/dev/null || echo 125)
    findings=$(grep -ac "runtime error\|ERROR: AddressSanitizer\|ERROR: LeakSanitizer\|WARNING: ThreadSanitizer" "$log")
    checks=$(sed -n 's/^PianoFastrpc process tests: \([0-9]*\) checks.*/\1/p' "$log")
    total=$((total + ${checks:-0}))
    if [ $rc -ne 0 ] || [ "$findings" != 0 ] || [ -z "$checks" ]; then
        bad=1
        echo "FAIL: cases ${groups[$i]}: exit $rc, sanitizer findings $findings"
        grep -a "^FAIL\|fake DSP\|process shim\|runtime error\|ERROR: \|WARNING: Thr\|SUMMARY" "$log" | head -5 | cut -c1-190
    fi
done
[ $bad -eq 0 ] && echo "PianoFastrpc process tests: $total checks, 0 failures"
exit $bad
