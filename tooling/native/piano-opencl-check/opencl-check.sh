#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# OpenCL on a tablet, in less than a minute, from the Mac its USB cable goes to (W-549):
#   opencl-check.sh pad1|pad2      builds the program here, runs it on the tablet as the user who logs in by ssh
#   opencl-check.sh here           the same on this Mac
# It needs no root and no unlocked screen, takes no lock and changes nothing but one file of its own, which it removes.
# Exit status: 0 every number is right, 1 something is wrong, 2 the tablet has no OpenCL GPU device, 3 it did not run.
set -u
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
pad=${1:-}; pssh=${PSSH:-/tmp/pssh.sh}; remote=/private/var/tmp/piano-opencl-check.$$
case $pad in pad1|pad2|here) ;; *) echo "usage: $0 pad1|pad2|here" >&2; exit 64 ;; esac
out=$(mktemp -d "${TMPDIR:-/tmp}/opencl-check.XXXXXX") || exit 3
trap 'rm -f "$out/opencl-check" "$out/log"; rmdir "$out"' EXIT
xcrun --sdk macosx clang -arch arm64 -mmacosx-version-min=14.0 -O1 -Wall -Werror \
    -Wno-deprecated-declarations "$here/opencl-check.c" -framework OpenCL -o "$out/opencl-check" || exit 3
if [ "$pad" = here ]; then
    "$out/opencl-check" > "$out/log" 2>&1; status=$?
else
    "$pssh" "$pad" "cat > $remote && chmod 755 $remote" < "$out/opencl-check" || { echo "no connection to $pad" >&2; exit 3; }
    # The program's own limit is 45 s: a GPU job that never ends must not keep the row.
    "$pssh" "$pad" "sw_vers -buildVersion; perl -e 'alarm 45; exec @ARGV' $remote; s=\$?; rm -f $remote; echo exit \$s" \
        < /dev/null > "$out/log" 2>&1
    status=$(sed -n 's/^exit //p' "$out/log" | tail -1)
fi
cat "$out/log"
case ${status:-} in 0|1|2) exit "$status" ;; *) echo "FAIL opencl: the program ended with ${status:-no status}"; exit 3 ;; esac
