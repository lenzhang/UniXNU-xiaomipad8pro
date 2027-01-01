#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Shaders with debug information on a tablet, in less than a minute, from the Mac its USB cable goes to (W-574):
#   debug-library-check.sh pad1|pad2    builds the program here, runs it on the tablet as the user who logs in by ssh
#   debug-library-check.sh here         the same on this Mac
# It needs no root and no unlocked screen, takes no lock and changes nothing but one file of its own, which it removes.
# Exit status: 0 the pictures are the same, 1 something is wrong, 2 there is no Metal device, 3 it did not run.
set -u
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
pad=${1:-}; pssh=${PSSH:-/tmp/pssh.sh}; remote=/private/var/tmp/piano-debug-library-check.$$
case $pad in pad1|pad2|here) ;; *) echo "usage: $0 pad1|pad2|here" >&2; exit 64 ;; esac
out=$(mktemp -d "${TMPDIR:-/tmp}/debug-library-check.XXXXXX") || exit 3
trap 'rm -rf "$out"' EXIT
sections=()
for build in plain "variables -g" "lines -gline-tables-only -frecord-sources"; do
    read -r name flags <<< "$build"
    # shellcheck disable=SC2086
    xcrun --sdk macosx metal -std=metal3.1 -mmacosx-version-min=14.0 $flags "$here/debug-library-check.metal" \
        -o "$out/$name.metallib" || exit 3
    sections+=("-Wl,-sectcreate,__DATA,$name,$out/$name.metallib")
done
xcrun --sdk macosx clang -arch arm64 -mmacosx-version-min=14.0 -O1 -Wall -Werror -fobjc-arc "$here/debug-library-check.m" \
    "${sections[@]}" -framework Foundation -framework Metal -framework CoreGraphics -o "$out/check" || exit 3
if [ "$pad" = here ]; then
    "$out/check" > "$out/log" 2>&1; status=$?
else
    "$pssh" "$pad" "cat > $remote && chmod 755 $remote" < "$out/check" || { echo "no connection to $pad" >&2; exit 3; }
    # A GPU job that never ends must not keep the row.
    "$pssh" "$pad" "sw_vers -buildVersion; perl -e 'alarm 45; exec @ARGV' $remote; s=\$?; rm -f $remote; echo exit \$s" \
        < /dev/null > "$out/log" 2>&1
    status=$(sed -n 's/^exit //p' "$out/log" | tail -1)
fi
cat "$out/log"
case ${status:-} in 0|1|2) exit "$status" ;; *) echo "FAIL debug-library: the program ended with ${status:-no status}"; exit 3 ;; esac
