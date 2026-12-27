#!/bin/sh
# SPDX-License-Identifier: MIT
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
TMP=$(mktemp -d "${TMPDIR:-/tmp}/k27-mmap-align.XXXXXX")
trap 'rm -f "$TMP/patched" "$TMP/unpatched" "$TMP/unpatched.log"; rmdir "$TMP"' EXIT HUP INT TERM
CC=${CC:-clang}
CFLAGS="-std=c11 -O1 -Wall -Wextra -Werror -fno-omit-frame-pointer -fsanitize=address,undefined"

# shellcheck disable=SC2086
"$CC" $CFLAGS "$ROOT/tooling/k27/test-k27-mmap-align.c" -o "$TMP/patched"
"$TMP/patched"

# shellcheck disable=SC2086
"$CC" $CFLAGS -DK27_MMAP_ALIGN_UNPATCHED=1 \
    "$ROOT/tooling/k27/test-k27-mmap-align.c" -o "$TMP/unpatched"
if "$TMP/unpatched" >"$TMP/unpatched.log" 2>&1; then
    printf 'FAIL: the unpatched control passed\n' >&2
    exit 1
fi
if ! grep -q 'unaligned addr=' "$TMP/unpatched.log"; then
    printf 'FAIL: the unpatched control failed for an unexpected reason\n' >&2
    while IFS= read -r line; do printf '%s\n' "$line" >&2; done <"$TMP/unpatched.log"
    exit 1
fi
printf 'PASS: unpatched control failed the natural-alignment check as expected\n'
