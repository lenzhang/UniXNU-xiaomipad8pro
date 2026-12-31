#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host test of the pen's path and of the panel's numbers through PianoTouch.cpp (ASan/UBSan; the delivery against the frame thread also TSan): pen_delivery_host.cpp over the functions pen_delivery_sources.py takes
# out of the kext's source. macOS only: it reads the events by the SDK's own IOLLEvent.h. PIANO_TOUCH_SOURCE: another PianoTouch.cpp.
set -euo pipefail
[ "$(uname)" = Darwin ] || { echo "SKIP: needs the macOS SDK's IOLLEvent.h"; exit 0; }
P=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
python3 "$P/tests/pen_delivery_sources.py" "${PIANO_TOUCH_SOURCE:-$P/PianoTouch.cpp}" "$T/pen_delivery.inc"
python3 - "$P/tests" "$T" <<'PY'
import importlib.util, json, pathlib, subprocess, sys
tests, out = map(pathlib.Path, sys.argv[1:])
tool = tests.parents[2] / 'tooling/k27/gen-touch-calibration.py'
spec = importlib.util.spec_from_file_location('gen', tool)
gen = importlib.util.module_from_spec(spec)
spec.loader.exec_module(gen)
doc = json.loads((tests / 'synthetic-calibration.json').read_text())   # and a pen as calibration_gen_test.py makes one: no real number
doc['m80p'] = {key: list(range(7, 7 + 53 * count, 53)) if key.startswith('mapping') else list(range(count)) if count > 1 else number
               for number, (key, count) in enumerate(gen.PEN_FIELDS, 3)}
doc['m80p'].update(calibration_enabled=True, edge_40_left=-5)
(out / 'made-up.json').write_text(json.dumps(doc))
subprocess.run([sys.executable, tool, '--numbers', out / 'numbers.bin', out / 'made-up.json'], check=True, stderr=subprocess.DEVNULL)
PY
build() {   # build SANITIZERS PROGRAM
  "${CXX:-c++}" -std=c++20 -O1 -g -Wall -Wextra -Werror -Wno-elaborated-enum-base -fsanitize="$1" -fno-sanitize-recover=all \
    -fno-omit-frame-pointer -I "$P" -I "$P/../include" -DPIANO_PEN_DELIVERY="\"$T/pen_delivery.inc\"" "$P/tests/pen_delivery_host.cpp" \
    -o "$T/$2"
}
build address,undefined pen_delivery_host
"$T/pen_delivery_host" "$T/numbers.bin"
build thread pen_delivery_race
"$T/pen_delivery_race" race
