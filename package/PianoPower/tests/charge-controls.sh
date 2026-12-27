#!/bin/bash
# Who may set the charge controls: the decision (charge_controls_host.cpp over ChargeControls.h) and PianoPower's own request
# path (charge_requests_host.cpp over the functions cut out of PianoPower.cpp). Host only.
#   charge-controls.sh [tree]   tree: the checkout whose request path is tested (default: this one)
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
tree=$(cd "${1:-$here/../../..}" && pwd)
P=$tree/package/PianoPower
T=$(mktemp -d "${TMPDIR:-/tmp}/charge-controls.XXXXXXXX")
trap 'rm -rf -- "$T"' EXIT
python3 - "$P/PianoPower.cpp" "$T" <<'PY'
import pathlib, re, sys
source, out = pathlib.Path(sys.argv[1]).read_text(), pathlib.Path(sys.argv[2])
def function(name):
    at = re.search(r'^\w+ PianoPower::' + name + r'\(', source, re.M).start()
    return source[at:source.index('\n}\n', at) + 3]
(out / 'charge_request.inc').write_text(re.search(r'^  struct ChargeRequest \{.*$', source, re.M).group() + '\n')
(out / 'charge_code.inc').write_text(''.join(map(function, ('setProperties', 'applyChargeRequest', 'queueShipLimit'))))
PY
flags=(-Wall -Wextra -Werror -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -I "$T" -I "$P" -I "$here/../../include/tests/host")
"${CC:-cc}" -std=c11 "${flags[@]}" -c "$P/ChargePolicy.c" -o "$T/ChargePolicy.o"
for test in charge_controls_host charge_requests_host; do
  [[ $test == charge_controls_host && ! -f $P/ChargeControls.h ]] && continue
  "${CXX:-c++}" -std=c++20 "${flags[@]}" "$here/$test.cpp" "$T/ChargePolicy.o" -o "$T/$test"
  "$T/$test"
done
