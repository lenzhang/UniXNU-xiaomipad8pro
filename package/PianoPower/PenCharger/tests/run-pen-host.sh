#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# The pen charger's host tests: the state machine over the wire (pen_charger.cpp) and the whole path with PianoPower's shipping
# worker code (pen_worker_host.cpp), and the dock pins' shared wake-up (pin_wake_host.cpp). Host only.
#   run-pen-host.sh [worker]   worker: the PianoPower.cpp whose worker is tested (default: this tree's)
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
tree=$(cd "$here/../../../.." && pwd)
P=$tree/package/PianoPower
worker=${1:-$P/PianoPower.cpp}
T=$(mktemp -d "${TMPDIR:-/tmp}/pencharger.XXXXXXXX")
trap 'rm -rf -- "$T"' EXIT
python3 "$P/tests/portcharge_source.py" "$worker" "$T"
[ ! -s "$T/portcharge_pen.inc" ] || echo '#define PORTCHARGE_HAS_PEN 1' >> "$T/portcharge_pen.inc"
awk '/^constexpr uint32_t kMagic = 0x50544951u/{f=1; print "namespace tlmm {"} f{print} f&&/^inline void summaryHandler/{h=1} h&&/^}/{print "}"; exit}' \
  "$tree/package/common/PianoIrq.h" > "$T/pin_wake.inc"
python3 "$tree/tooling/firmware/make-fwset-header.py" --sets "$tree/firmware/known-sets" --sets "$P/tests/fixtures/fwsets" --out-dir "$T" >/dev/null
flags=(-Wall -Wextra -Werror -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -I "$T" -I "$here/shim" -I "$P" -I "$tree/package/include")
"${CXX:-c++}" -std=c++20 "${flags[@]}" "$here/pen_charger.cpp" -o "$T/pen_charger" & a=$!
"${CXX:-c++}" -std=c++20 "${flags[@]}" -c "$here/pen_worker_host.cpp" -o "$T/worker.o" & b=$!
"${CXX:-c++}" -std=c++20 "${flags[@]}" -Wno-unused-function -I "$tree/package/common" "$here/pin_wake_host.cpp" -o "$T/pin_wake_host" & p=$!
(for f in "$P/PianoMca.c" "$P/ChargePolicy.c" "$P/ChargePumpSession.c" "$P/ChargeMipps.c" "$P/PortEvents.c" "$T/PianoFwSets.c"; do
  "${CC:-cc}" -std=c11 "${flags[@]}" -DPIANO_PORT_EVENTS_TEST -c "$f" -o "$T/$(basename "$f" .c).o" || exit 1
done) & c=$!
rc=0
wait $a || rc=1; wait $b || rc=1; wait $c || rc=1; wait $p || rc=1   # every build ends first: the trap removes their directory
[ $rc = 0 ] || exit 1
"${CXX:-c++}" -fsanitize=address,undefined "$T"/*.o -o "$T/pen_worker_host"
"$T/pen_charger" || rc=1
"$T/pen_worker_host" || rc=1
"$T/pin_wake_host" || rc=1
exit $rc
