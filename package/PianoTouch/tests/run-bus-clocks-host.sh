#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host test of the SPI engine's clocks across a system sleep (ASan/UBSan): bus_clocks_host.cpp over PianoTouch.cpp's own functions.
set -euo pipefail
P=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
python3 -B - "$P" "$T/bus_clocks.inc" <<'PY'
import sys
from pathlib import Path
package = Path(sys.argv[1])
sys.path.insert(0, str(package.parent / 'include/tests'))
from hid_delivery_sources import function
source = (package / 'PianoTouch.cpp').read_text()
head = source[source.index('struct GccVoteResult {'):source.index('static GccVoteResult voteSe2Clocks(')]
heads = ('static GccVoteResult voteSe2Clocks(bool on = true)', 'void PianoTouch::se2Power(bool on)', 'bool PianoTouch::se2Clocked()',
         'void PianoTouch::park()')
Path(sys.argv[2]).write_text(head + '\n'.join(function(source, h) for h in heads))
PY
"${CXX:-c++}" -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
  -DPIANO_BUS_CLOCKS="\"$T/bus_clocks.inc\"" "$P/tests/bus_clocks_host.cpp" -o "$T/bus_clocks_host"
"$T/bus_clocks_host"
