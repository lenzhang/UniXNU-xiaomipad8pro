#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Run from the composed tree with nice -n 19 sh tests/startup4.sh.
set -eu
cd "$(dirname "$0")/.."
dir=$(mktemp -d "$PWD/tests/startup4.XXXXXX")
trap 'rm -rf "$dir"' EXIT
export TMPDIR="$dir"
jobs=tooling/userland/startup-jobs
clang -Wall -Wextra -Werror -I "$jobs" tests/startup4.c -o "$dir/test"
cd "$dir"
ulimit -c 0
failed=0
for case_name in choices once; do
    printf '%s ' "$case_name"
    ./test "$case_name" || failed=1
done
exit "$failed"
