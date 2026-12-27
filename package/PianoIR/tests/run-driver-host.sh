#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# PianoIR.cpp verbatim on the host: run-driver-host.sh [DIR for the programs]. It has AArch64 instructions, so only such a host runs it.
set -euo pipefail
case $(uname -m) in
  arm64|aarch64) ;;
  *) echo "SKIP setpower_host, gpi_host (PianoIR.cpp's AArch64 instructions)"; exit 0;;
esac
P=$(cd "$(dirname "$0")/.." && pwd); D=$P/../..
if [ $# = 0 ]; then O=$(mktemp -d "${TMPDIR:-/tmp}/piano-ir-host.XXXXXX"); trap 'rm -r -- "$O"' EXIT; else O=$1; fi
INC=(-I "$P" -I "$D/package/PianoTouch" -I "$D/package/PianoDwc3" -I "$D/package/include")
HOST_FLAGS=(-O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
"${CC:-cc}" -std=c11 "${HOST_FLAGS[@]}" -I "$P" -c "$D/package/PianoTouch/GeniSpi.c" -o "$O/geni_spi.host.o"
# 1b PianoIR.cpp's setPowerState against a mocked map (hostkit/): kOn before run() maps touches no bus - the
#    ab-0449 abort (rd32(0 + kGccVote)) faults on the host when the guard is gone. PianoIR.cpp compiled
#    verbatim; its unused-parameter warnings belong to the kernel recipe, not the host flags.
"${CXX:-c++}" -std=c++20 "${HOST_FLAGS[@]}" -I "$P/tests/hostkit" "${INC[@]}" "$P/tests/setpower_host.cpp" \
  "$O/geni_spi.host.o" -o "$O/setpower_host"
"$O/setpower_host"
# 1c the mock-GPI sequence: PianoIR.cpp verbatim + the simulated engine (its IODelay is a real usleep, so the
#    kext's bounded polls span the simulator's ticks)
"${CXX:-c++}" -std=c++20 "${HOST_FLAGS[@]}" -I "$P/tests/hostkit" "${INC[@]}" "$P/tests/gpi_host.cpp" \
  "$O/geni_spi.host.o" -o "$O/gpi_host"
"$O/gpi_host" 2> >(grep -v '^PianoIR:' >&2)
