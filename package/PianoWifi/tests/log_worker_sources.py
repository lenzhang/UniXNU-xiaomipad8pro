#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 Leo Zhang.
"""Take the held log and its helper out of PianoWifi.cpp for tests/log_worker_host.cpp.

    log_worker_sources.py OUT_FILE [PianoWifi.cpp]
"""
import sys
from pathlib import Path

sys.dont_write_bytecode = True
from latewifi_sources import region  # noqa: E402

if len(sys.argv) not in (2, 3):
    raise SystemExit(__doc__)
path = Path(sys.argv[2]) if len(sys.argv) == 3 else Path(__file__).resolve().parents[1] / 'PianoWifi.cpp'
Path(sys.argv[1]).write_text(region(path.read_text(), 'constexpr unsigned kDeferLines = ', 'extern volatile uint32_t gStopRequested;'))
