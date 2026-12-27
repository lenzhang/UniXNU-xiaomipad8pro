#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Run from the composed tree with nice -n 19 sh tests/startup4.sh.
set -eu
cd "$(dirname "$0")/.."
dir=$(mktemp -d "$PWD/tests/startup4.XXXXXX")
trap 'rm -rf "$dir"' EXIT
export TMPDIR="$dir"
jobs=tooling/userland/startup-jobs
src=$PWD/tooling/userland
clang -Wall -Wextra -Werror -I "$jobs" tests/startup4.c -o "$dir/test"
sed '/^static int session_directory(/,/^}/d; s/session_directory(scope, session, sizeof(session))/state(session, sizeof(session))/' \
    "$jobs/PianoHelper.c" > "$dir/session-helper.c"
clang -Wall -Wextra -Werror -I "$dir" -I "$jobs" tests/startup4-session.c -o "$dir/session"
cd "$dir"
ulimit -c 0
failed=0
for case_name in choices once dependencies failures; do
    printf '%s ' "$case_name"
    ./test "$case_name" || failed=1
done
for case_name in autologin handoff opt-out; do
    printf '%s ' "$case_name"
    ./session "$case_name" || failed=1
done
/bin/sh "$src/../../tests/startup4-policy.sh" "$src" || failed=1
exit "$failed"
