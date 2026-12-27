#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the native boot cover and snapshot callback with a host scanout double."""
import os
from pathlib import Path
import subprocess
import tempfile

tests = Path(__file__).resolve().parent
driver = (tests.parent / "NativeGopDisplay.cpp").read_text()
methods = (
    "static gopbootcover::Picture bootPicture(",
    "int NativeGopDisplay::copyBootArtwork(",
    "int NativeGopDisplay::saveBootArtwork(",
    "bool NativeGopDisplay::coverBootSwap(",
)
bodies = []
for method in methods:
    start = driver.index(method)
    bodies.append(driver[start:driver.index("\n}", start) + 2])

# The copyworker's DSB orders the writes with respect to the physical DPU.
# The fake flip observes the same bytes synchronously on any host architecture.
with tempfile.TemporaryDirectory() as tmp:
    source = Path(tmp) / "boot_cover.cpp"
    source.write_text('#include "boot_cover_fixture.h"\n' +
                      "\n".join(bodies).replace('__asm__ volatile("dsb sy" ::: "memory");', ''))
    binary = source.with_suffix('')
    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++20", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-I", tests, source, "-o", binary], check=True)
    subprocess.run([binary], check=True)
