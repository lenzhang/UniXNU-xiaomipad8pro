#!/bin/bash
# Whose values the battery shows when a gauge misses, from the shipping source (gauge_owner_host.cpp). Host only.
#   gauge_owner.sh [tree]   tree: the checkout whose package/PianoPower is tested (default: this one)
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
tree=$(cd "${1:-$here/../../..}" && pwd)
P=$tree/package/PianoPower
T=$(mktemp -d "${TMPDIR:-/tmp}/gauge-owner.XXXXXXXX")
trap 'rm -rf -- "$T"' EXIT
python3 "$here/gauge_owner_source.py" "$P/PianoPower.cpp" "$T"
python3 "$tree/tooling/firmware/make-fwset-header.py" --sets "$tree/firmware/known-sets" --sets "$here/fixtures/fwsets" --out-dir "$T"
flags=(-Wall -Wextra -Werror -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -I "$T" -I "$P" -I "$tree/package/include")
objects=()
for f in "$P/PianoMca.c" "$P/ChargePolicy.c" "$P/AcDebounce.c" "$T/PianoFwSets.c"; do
  o=$T/$(basename "$f" .c).o
  "${CC:-cc}" -std=c11 "${flags[@]}" -c "$f" -o "$o"
  objects+=("$o")
done
"${CXX:-c++}" -std=c++20 "${flags[@]}" -I "$here/power-source" -I "$here" "$here/gauge_owner_host.cpp" "${objects[@]}" -o "$T/gauge_owner_host"
"$T/gauge_owner_host"
