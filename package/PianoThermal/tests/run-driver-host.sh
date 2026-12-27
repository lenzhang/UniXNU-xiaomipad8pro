#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# PianoThermal.cpp whole on the host: the thread stopped at every place of a pass, the scenes and the memory pressure rules.
# It has AArch64 instructions, so only such a host runs it.
set -euo pipefail
case $(uname -m) in
  arm64|aarch64) ;;
  *) echo "SKIP test_thermal_stall, scene_replay, pressure_replay (PianoThermal.cpp's AArch64 instructions)"; exit 0;;
esac
cd "$(dirname "$0")"
for t in scene_replay pressure_replay test_thermal_stall; do python3 -B "$t.py"; done
