#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 Leo Zhang. All rights reserved.
"""Offline checks at the path used by the native Bluetooth build recipe."""
from pathlib import Path
import os
import subprocess
import sys
import tempfile

here = Path(__file__).resolve().parent
driver = here.parents[3] / 'package/PianoBluetooth'
subprocess.run([sys.executable, '-B', str(here / 'test-stock-manifest.py')], check=True)
for name in ('stock_dequeue.py', 'run-tty-host.py'):
    subprocess.run([sys.executable, '-B', str(driver / 'tests' / name)], check=True)
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'stock_h4_host'
    subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-O2', '-Wall', '-Wextra', '-Werror',
                    '-I', str(driver), str(driver / 'tests/stock_h4_host.cpp'), '-o', str(exe)], check=True)
    subprocess.run([exe], check=True)
