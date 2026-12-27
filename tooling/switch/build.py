#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Native build of Piano boot-switch. Packaging handles signing."""
import argparse
import os
from pathlib import Path
import subprocess

if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", type=Path, required=True)
    out = parser.parse_args().host
    out.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-D_GNU_SOURCE", "-D_DARWIN_C_SOURCE",
                    "-O2", "-Wall", "-Wextra", "-Werror", Path(__file__).with_name("boot-switch.c"),
                    "-o", out], check=True)
