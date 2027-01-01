#!/bin/bash
# What a computer, a dock and a charger on the USB-C port give and are shown as, from the shipping source (charge_source_host.cpp).
# Host only.
#   charge_source.sh [tree [case]]   tree: the checkout whose package/PianoPower is tested (default: this one)
# CHARGE_SOURCE_HOST=mipps_attach_host: that host, on the same wire, instead.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
name=${CHARGE_SOURCE_HOST:-charge_source_host}
tree=$(cd "${1:-$here/../../..}" && pwd)
P=$tree/package/PianoPower
T=$(mktemp -d "${TMPDIR:-/tmp}/charge-source.XXXXXXXX")
trap 'rm -rf -- "$T"' EXIT
python3 "$here/portcharge_source.py" "$P/PianoPower.cpp" "$T"
python3 "$here/charge_source_source.py" "$P/PianoPower.cpp" "$T"
python3 "$tree/tooling/firmware/make-fwset-header.py" --sets "$tree/firmware/known-sets" --sets "$here/fixtures/fwsets" --out-dir "$T"
flags=(-Wall -Wextra -Werror -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -I "$T" -I "$P" -I "$tree/package/include" -I "$tree/package/PianoDwc3")
# Compiled and linked apart: one step would run dsymutil on it, most of the time it takes.
c=("${CC:-cc}" -std=c11 "${flags[@]}" -DPIANO_PORT_EVENTS_TEST -c)
cxx=("${CXX:-c++}" -std=c++20 "${flags[@]}" -Wno-unused-function)
(
  cd "$T"
  "${cxx[@]}" -c "$here/$name.cpp" & host=$!
  "${cxx[@]}" -c "$tree/package/PianoDwc3/UsbIdentity.cpp" & identity=$!
  printf '%s\0' "$P/PianoMca.c" "$P/ChargePolicy.c" "$P/ChargePumpSession.c" "$P/ChargeMipps.c" "$P/AcDebounce.c" "$P/PortEvents.c" PianoFwSets.c |
    xargs -0 -n 1 -P 2 "${c[@]}"
  wait $identity
  wait $host
)
"${cxx[@]}" "$T"/*.o -o "$T/$name"
"$T/$name" ${2+"$2"}
