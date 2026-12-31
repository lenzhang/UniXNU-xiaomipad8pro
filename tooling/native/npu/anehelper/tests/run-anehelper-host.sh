#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host tests of the neural-engine helper (ASan + UBSan builds, synthetic graphs and models): the graph reader and the
# model.mil route with the plain executor, the translation for the DSP with the skeleton's own operators on a model of the
# DSP's units, the request handling behind a fake transport with the real children, those children's failures, and the
# helper's own programs with a stand-in for the kext. With ANEMIL_REFERENCE_DIR (a private folder) also real models against
# the outputs of a Mac's engine. The suites run side by side; each one's output is shown when it is done.
# ANEHELPER_PLAIN=1: every build without the sanitizers.
# The suites with time limits measure this Mac first (hostpace.py); one that finds it too slow runs once more, alone, after
# the others. Status 0: passed; 1: a failure; 75: no failure, but at least one suite is VOID because the Mac is too slow
# right now even then (neither passed nor failed: run it again later).
set -uo pipefail
cd "$(dirname "$0")"
work="$(mktemp -d)"; trap 'rm -r "$work"' EXIT
mkdir "$work/build"
export ANEHELPER_TEST_BUILD="$work/build" PYTHONDONTWRITEBYTECODE=1
# One suite first: its build is the one the others then find.
suites=(test_anemil test_anecore test_anecache test_anehelper_main test_aneinstalled test_anecpu test_anehostile test_anenpu test_anedsp:1/3 test_anedsp:2/3 test_anedsp:3/3)
[ -d "${ANEMIL_REFERENCE_DIR:-}/models" ] && suites+=(test_anemil_reference)
failed=0 void="" slow=()
python3 test_anegraph_c.py "$@" || failed=1
pids=()
for i in "${!suites[@]}"; do
    s="${suites[$i]}" part=""
    [[ $s == *:* ]] && part="${s#*:}" s="${s%:*}"
    ANEDSP_PART="${part:-1/1}" python3 "$s.py" "$@" > "$work/$i.log" 2>&1 & pids+=($!)
done
for i in "${!suites[@]}"; do
    wait "${pids[$i]}"; status=$?
    echo "== ${suites[$i]}"; cat "$work/$i.log"
    if [ $status = 75 ]; then slow+=("$i"); elif [ $status != 0 ]; then failed=1; fi
done
# The suites above slow each other down on a Mac with few cores: one that was VOID beside them runs once more on its own.
for i in ${slow[@]+"${slow[@]}"}; do
    s="${suites[$i]}" part=""
    [[ $s == *:* ]] && part="${s#*:}" s="${s%:*}"
    ANEDSP_PART="${part:-1/1}" python3 "$s.py" "$@" > "$work/$i.log" 2>&1; status=$?
    echo "== ${suites[$i]}, alone"; cat "$work/$i.log"
    if [ $status = 75 ]; then void+=" ${suites[$i]}"; elif [ $status != 0 ]; then failed=1; fi
done
[ -z "$void" ] || echo "VOID (host too slow), neither passed nor failed:$void"
[ $failed = 0 ] && [ -n "$void" ] && exit 75
exit $failed
