#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Compile the actual ABI 2 client, wake and admission methods with CPU-only lock and descriptor fixtures."""
import os
from pathlib import Path
import subprocess
import sys

camera = Path(sys.argv[1])  # exported package/PianoCamera, after applying the topic
build = Path(sys.argv[2])   # contains the generated CameraTables.h
source = (camera / "PianoCamera.cpp").read_text()
fixture = Path(__file__).with_name("client-host.cpp.in").read_text()


def section(begin, end):
    start = source.index(begin)
    return source[start:source.index(end, start)]


client = section("class PianoCameraUserClient :", "  IOReturn externalMethod(") + "};\n"
client += section("// The signed provider can use ABI 2.", "IOReturn PianoCameraUserClient::focusMethod(")
client += source[source.index("IOReturn PianoCamera::setPowerState("):].split("\n}", 1)[0] + "\n}\n"
binary = build / ("client-" + camera.parent.parent.name)
subprocess.run([os.environ.get("CXX", "c++"), "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-I", camera, "-I", build,
                "-x", "c++", "-", "-o", binary], input=fixture.replace("// CLIENT METHODS", client), text=True, check=True)
sys.exit(subprocess.run([binary]).returncode)
