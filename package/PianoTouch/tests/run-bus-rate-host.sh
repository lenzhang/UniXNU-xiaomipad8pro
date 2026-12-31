#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host test of the SPI rate at the first start (ASan/UBSan): bus_rate_host.cpp over PianoTouch.cpp's own functions.
set -euo pipefail
P=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
python3 -B - "$P" "$T/bus_rate.inc" <<'PY'
import re, sys
from pathlib import Path
package = Path(sys.argv[1])
sys.path.insert(0, str(package.parent / 'include/tests'))
from hid_delivery_sources import function
source = (package / 'PianoTouch.cpp').read_text()
rates = re.findall(r'^constexpr uint32_t kStockKhz = .*;$', source, re.M)
assert len(rates) == 1, rates
heads = ('bool PianoTouch::halfRate()', 'bool PianoTouch::identify()', 'bool PianoTouch::firmware()')
Path(sys.argv[2]).write_text('\n'.join(rates + [function(source, h) for h in heads]))
PY
"${CXX:-c++}" -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
  -DPIANO_BUS_RATE="\"$T/bus_rate.inc\"" "$P/tests/bus_rate_host.cpp" -o "$T/bus_rate_host"
"$T/bus_rate_host"
