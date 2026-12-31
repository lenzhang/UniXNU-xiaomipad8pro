#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Run with nice -n 19 inside an isolated paired source export.
set -eu
cd "$(dirname "$0")/../../../.."
p=package/PianoTorch
t=tooling/native/piano-torch
o=$(mktemp -d "$PWD/.torch-pair.XXXXXXXX")
trap 'rm -rf "$o"' EXIT
export TMPDIR="$o/"
# Compile the actual property, worker and power paths. Exclude all mapping, MMIO, thread startup
# and device discovery. Names used by the CF client are resolved only by RegistryStandIn.h.
python3 - "$o" "$p" "$t" <<'PY'
from pathlib import Path
import sys
out, driver, client = map(Path, sys.argv[1:])
s = (driver/'PianoTorch.cpp').read_text()
def part(a,b):
    start = s.index(a)
    return s[start:s.index(b,start)]
priv = driver/'CallerPrivilege.h'
(out/'service.inc').write_text(
    (priv.read_text().replace('#include <IOKit/IOUserClient.h>', '') if priv.exists() else '') +
    part('struct Args {','void note(') +
    part('struct Request {','// The temperatures other') +
    part('void temperatureText(', '// ----') +
    part('void logOutcome(', '}  // namespace') +
    part('const char *PianoTorch::surveyHardware()', '// This kext') +
    part('void PianoTorch::run()', 'void PianoTorch::stop(') +
    s[s.index('IOReturn PianoTorch::setProperties('):])
for name in ('piano-torch.c', 'piano-torch-client.h'):
    code = (client/name).read_text().replace('#include <IOKit/IOKitLib.h>', '#include "RegistryStandIn.h"')
    (out/name).write_text(code.replace('#include <IOKit/IOMessage.h>', '#define kIOMessageServiceIsTerminated 0'))
PY
flags=(-I"$o" -I"$t" -I"$t/tests" -I"$p" -Wall -Wextra -Werror)
cc -std=c11 "${flags[@]}" -Dmain=cli -Dusleep=advanceClock -c "$o/piano-torch.c" -o "$o/cli.o"
c++ -std=c++20 "${flags[@]}" -c "$t/tests/PairHost.cc" -o "$o/service.o"
swiftc -parse-as-library -import-objc-header "$o/piano-torch-client.h" -I "$t/tests" \
  "$t/TorchCommands.swift" "$t/tests/PanelHost.swift" "$o/cli.o" "$o/service.o" -lc++ -o "$o/pair"
"$o/pair"
