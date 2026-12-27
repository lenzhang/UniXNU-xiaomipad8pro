#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# The driver's files with AArch64 instructions on the host: PianoCpuIcc.cpp, and PianoThermal.cpp whole with the thread stopped at every
# place of a pass, the scenes and the memory pressure rules. Only an arm64 computer runs them.
set -euo pipefail
case $(uname -m) in
  arm64|aarch64) ;;
  *) echo "SKIP cpu_icc_host, test_thermal_stall, scene_replay, pressure_replay (the driver's AArch64 instructions)"; exit 0;;
esac
cd "$(dirname "$0")"
O=$(mktemp -d "${TMPDIR:-/tmp}/piano-thermal-host.XXXXXX"); trap 'rm -r -- "$O"' EXIT
flags=(-O2 -Wall -Wextra -Werror)
if [[ ${PIANO_THERMAL_HOST_SANITIZE:-0} == 1 ]]; then flags+=(-g -fsanitize=address,undefined -fno-sanitize-recover=all)
else flags+=(-Wframe-larger-than=384); fi
RPMH=../../PianoA830/adreno830/platform/sm8750   # the shared RPMh implementation
"${CC:-cc}" -std=c11 "${flags[@]}" -c "$RPMH/Sm8750Rpmh.c" -o "$O/Sm8750Rpmh.o"
"${CXX:-c++}" -std=c++20 "${flags[@]}" -I cpu_icc_kernel -I .. -I ../../include -I "$RPMH" cpu_icc_host.cpp "$O/Sm8750Rpmh.o" -o "$O/cpu_icc_host"
"$O/cpu_icc_host"
for t in scene_replay pressure_replay test_thermal_stall; do python3 -B "$t.py"; done
