#!/bin/bash
# The charger worker's port and charger transport, from the shipping source (portcharge_host.cpp). Host only.
#   portcharge.sh [tree [case]]   tree: the checkout whose package/PianoPower is tested (default: this one)
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
tree=$(cd "${1:-$here/../../..}" && pwd)
P=$tree/package/PianoPower
T=$(mktemp -d "${TMPDIR:-/tmp}/portcharge.XXXXXXXX")
trap 'rm -rf -- "$T"' EXIT
python3 "$here/portcharge_source.py" "$P/PianoPower.cpp" "$T"
python3 "$tree/tooling/firmware/make-fwset-header.py" --sets "$tree/firmware/known-sets" --sets "$here/fixtures/fwsets" --out-dir "$T"
flags=(-Wall -Wextra -Werror -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -I "$T" -I "$P" -I "$tree/package/include")
objects=()
for f in "$P/PianoMca.c" "$P/ChargePolicy.c" "$P/ChargePumpSession.c" "$P/ChargeMipps.c" "$P/PortEvents.c" "$T/PianoFwSets.c"; do
  o=$T/$(basename "$f" .c).o
  "${CC:-cc}" -std=c11 "${flags[@]}" -DPIANO_PORT_EVENTS_TEST -c "$f" -o "$o" &
  objects+=("$o")
done
wait
"${CXX:-c++}" -std=c++20 "${flags[@]}" "$here/portcharge_host.cpp" "${objects[@]}" -o "$T/portcharge_host"
"$T/portcharge_host" ${2+"$2"}
