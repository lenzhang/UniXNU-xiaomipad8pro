#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Every row of smallwork and smallwork_best in about a minute, with the median, the lowest and the highest of its rounds.
#   run.sh [ROUNDS] [SECONDS]      7 rounds of 0.5 s for a kind of smallwork, and as many runs of smallwork_best
# The rounds go through all rows one after the other, so that a change of the clock or of the load meets every row. Changes nothing.
set -euo pipefail
H=$(cd "$(dirname "$0")" && pwd)
rounds=${1:-7}
seconds=${2:-0.5}
kinds="syscall stat open fault fill thread pipe fork exec"
rows=$(mktemp -t smallwork)
trap 'rm -f "$rows"' EXIT
say() { printf '%-14s %s\n' "$1" "$2"; }
say kernel "$(sysctl -n kern.version | tr '\n' ' ')"
say macOS "$(sw_vers -buildVersion)"
say start "$(date '+%F %T'), up $(($(date +%s) - $(sysctl -n kern.boottime | sed 's/^{ sec = \([0-9]*\),.*/\1/'))) s, load $(sysctl -n vm.loadavg)"
say power "$(pmset -g batt | sed -n 1p)"
start=$SECONDS
for ((r = 0; r < rounds; r++)); do
  for kind in $kinds; do
    "$H/smallwork" "$kind" "$seconds" | awk '{ printf "smallwork: %s\t%s\n", $1, $2 }' >> "$rows"
  done
  "$H/smallwork_best" | sed -E 's/^(.*[^ ]) +([0-9]+)$/best of 9: \1	\2/' >> "$rows"
done
say rounds "$rounds, $((SECONDS - start)) s"
printf '\n%-46s %12s %12s %12s\n' 'ns each' median lowest highest
awk -F '\t' '!($1 in seen) { seen[$1]; print $1 }' "$rows" | while IFS= read -r row; do
  awk -F '\t' -v row="$row" '$1 == row { print $2 }' "$rows" | sort -n |
    awk -v row="$row" '{ v[NR] = $1 } END { printf "%-46s %12d %12d %12d\n", row, NR % 2 ? v[(NR + 1) / 2] : (v[NR / 2] + v[NR / 2 + 1]) / 2, v[1], v[NR] }'
done
