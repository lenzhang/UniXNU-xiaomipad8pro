#!/bin/bash
# SPDX-License-Identifier: MIT
# Host unit test of the front-end recorder (DirectFrontRecord.inc; cases in test_front_record.mm), plain and with
# ASan/UBSan. usage: test-front-record.sh      exit 0 only when both builds pass every case.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/front-record-test.XXXXXX") || exit 1
trap 'rm -rf "$out"' EXIT
rc=0
for san in none address,undefined; do
    flags=()
    [ "$san" != none ] && flags=(-fsanitize="$san" -fno-omit-frame-pointer -fno-sanitize-recover=undefined)
    bin="$out/test-front-record-${san%%,*}"
    if ! xcrun clang++ -std=c++17 -fobjc-arc -O1 -g -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-parameter \
        ${flags[@]+"${flags[@]}"} -I"$here/.." "$here/test_front_record.mm" -framework Foundation -framework Metal \
        -o "$bin" > "$out/build-${san%%,*}.log" 2>&1; then
        tail -30 "$out/build-${san%%,*}.log"; echo "FAIL front-record ($san): build"; rc=1; continue
    fi
    echo "== front-record ($san)"
    mkdir -p "$out/cases-${san%%,*}"
    FRONT_RECORD_TEST_DIR="$out/cases-${san%%,*}" "$bin" || rc=1
done
exit $rc
