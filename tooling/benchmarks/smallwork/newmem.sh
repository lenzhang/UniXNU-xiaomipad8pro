#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# The tablet row of k27 0236 and 0237 (W-456) in about a minute, without root: new memory, fork and program start in cycles of the CPU, then a
# check of memory with forks while memory is short. The last line is PASS, FAIL or NOT COMPLETE (memory never got short). Run it on the kernel before and on the one after.
#   newmem.sh [ROUNDS=60] [SECONDS=35] [LIMIT_MB=three quarters of the memory]
# The check takes memory until macOS calls it short, so close what must not be disturbed. It gives everything back.
set -uo pipefail
H=$(cd "$(dirname "$0")" && pwd)
echo "kernel  $(sysctl -n kern.version | tr '\n' ' ')"
echo "start   $(date '+%F %T'), load $(sysctl -n vm.loadavg), $(pmset -g batt | sed -n 1p)"
"$H/newmem" rows "${1:-60}" || { echo "FAIL: no rows"; exit 1; }
"$H/newmem" broken >/dev/null 2>&1
[ $? = 1 ] || { echo "FAIL: the check does not see a changed word"; exit 1; }
"$H/newmem" check "${2:-35}" ${3:+"$3"}
