# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Host builds of AppleKeyStoreState's sources against KeyStoreHost.h, for the tests beside it."""
from pathlib import Path
import re
import subprocess

TESTS = Path(__file__).resolve().parent
PACKAGE = TESTS.parent
PLAIN = ("-O2",)
SANITIZED = ("-O1", "-gline-tables-only", "-fsanitize=address,undefined", "-fno-sanitize-recover=all")
THREADS = ("-O1", "-gline-tables-only", "-fsanitize=thread")


def shims(work):
    """Every kernel header the sources name becomes the host double."""
    for source in [*PACKAGE.glob("*.cpp"), *PACKAGE.glob("*.h")]:
        for name in re.findall(r'#include <([\w./+]+\.h)>', source.read_text()):
            if name in ("stddef.h", "stdint.h", "string.h"):
                continue
            shim = work / "shims" / name
            shim.parent.mkdir(parents=True, exist_ok=True)
            shim.write_text('#pragma once\n#include "KeyStoreHost.h"\n')


def build(work, sources, output, flags, package=PACKAGE):
    command = ["c++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", *flags, "-I", str(work / "shims"),
               "-I", str(work), "-I", str(TESTS), "-I", str(package), *map(str, sources), "-o", str(output)]
    return subprocess.run(command, capture_output=True, text=True)
