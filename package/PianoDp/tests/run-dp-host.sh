#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
set -euo pipefail
D=$(cd "$(dirname "$0")/../../.." && pwd)
. "$D/tooling/pipeline/compute.sh"
if elsewhere "$0" "$@"; then exit 0; fi
CDPATH='' cd -- "$(dirname -- "$0")/../../.."
build_dir=$(mktemp -d "${TMPDIR:-/tmp}/piano-dp-host.XXXXXX")
trap 'rm -r -- "$build_dir"' EXIT

python3 tooling/dp/dp-phy-tables.py header data/dp "$build_dir/DpQmpTables.h"
# PianoMca.c maps its property ids through the firmware known-set tables (piano-fwset, firmware/known-sets/README.md): the
# generated PianoFwSets.h/.c in the build dir, and PianoFwSets.o linked wherever PianoMca.o is.
python3 tooling/firmware/make-fwset-header.py --out-dir "$build_dir/gen"
checks=(-O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
includes=(-I package/PianoDp -I package/PianoDpu -I package/PianoUsbHost -I package/PianoDwc3
          -I package/PianoPower -I package/include -I "$build_dir/gen")
for source in PortEvents PianoMca ChargePolicy; do
  "${CC:-cc}" -std=c11 "${checks[@]}" "${includes[@]}" -DPIANO_PORT_EVENTS_TEST \
    -c "package/PianoPower/$source.c" -o "$build_dir/$source.o"
done
"${CC:-cc}" -std=c11 "${checks[@]}" "${includes[@]}" -c "$build_dir/gen/PianoFwSets.c" -o "$build_dir/PianoFwSets.o"
run() {
  local test=$1
  shift
  "${CXX:-c++}" -std=c++20 "${checks[@]}" "${includes[@]}" -I "$build_dir" \
    "package/PianoDp/tests/$test.cpp" "$@" -o "$build_dir/$test"
  "$build_dir/$test"
}
run dp_host
run dp_way_host
run dp_d0_host
run dp_edid_aux_stress_host
run dp_aux_combo_phy_host package/PianoDp/DpAuxEngine.cpp package/PianoDp/DpComboPhy.cpp \
  "$build_dir/ChargePolicy.o" "$build_dir/PianoMca.o" "$build_dir/PianoFwSets.o"
run dp_sm8750_host package/PianoDp/DpSm8750.cpp package/PianoDp/DpAuxEngine.cpp package/PianoDp/DpComboPhy.cpp
run dp_d6_handoff_host "$build_dir/PortEvents.o" "$build_dir/PianoMca.o" "$build_dir/PianoFwSets.o"
TMPDIR="$build_dir" python3 -B package/PianoDp/tests/test_dp_connect_retry.py --sanitize
