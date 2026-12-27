#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 Leo Zhang.
"""Take level 8's receive turn out of PianoWifi.cpp for tests/awdl_transfer_host.cpp.

    awdl_transfer_sources.py OUT_FILE [PianoWifi.cpp]

The host test compiles the driver's own text. A source without AWDL beside the station's receive has no such part, and this fails.
"""
import sys
from pathlib import Path

BEGIN = '  const bool awdlRx = gAwdlBridge && gAwdlBridge->rxActive();\n'
END = '  level8FinishRxBatch();\n'

if len(sys.argv) not in (2, 3):
    raise SystemExit(__doc__)
path = Path(sys.argv[2]) if len(sys.argv) == 3 else Path(__file__).resolve().parents[1] / 'PianoWifi.cpp'
source = path.read_text()
if source.count(BEGIN) != 1:
    raise SystemExit(f'awdl_transfer_sources: the AWDL receive turn is there {source.count(BEGIN)} times, expected 1')
at = source.index(BEGIN)
Path(sys.argv[1]).write_text('// The receive turn of PianoWifi.cpp, as it is.\n' + source[at:source.index(END, at)])
