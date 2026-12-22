#!/bin/bash
# SPDX-License-Identifier: MIT
# Host self-test for dualsource: this Mac's GPU draws every picture right, and a library that gives
# the blender a wrong second colour fails with that colour named.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
tmp=$(mktemp -d "${TMPDIR:-/tmp}/dualsource-test.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

bash "$here/build.sh" "$tmp/dualsource" >/dev/null
"$tmp/dualsource"
while IFS='|' read -r second name; do
    bash "$here/build.sh" "$tmp/wrong" "-DSECOND=$second" >/dev/null
    if "$tmp/wrong" >"$tmp/log"; then
        echo "FAIL: a second colour of $second passes" >&2
        exit 1
    fi
    # Twelve of the thirteen blends read it (min and max ignore the factors): 3 formats, 2 sample
    # counts, 2 tile modes.
    count=$(grep -c "second colour is $name\$" "$tmp/log" || true)
    if [ "$count" -ne 144 ]; then
        echo "FAIL: $count of 144 pictures name '$name'" >&2
        exit 1
    fi
done <<'CASES'
in.first|the first colour
float4(0)|zero
float4(1)|one
CASES
echo "PASS dualsource: three wrong second colours are found and named"
