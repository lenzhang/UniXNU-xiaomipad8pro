#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""The product library holds no fake kernel, no stream walker and no way to select one."""
import re
import subprocess
import sys

TEST_ONLY = re.compile(
    r"MockTransport|GraphicsMock|streamwalk|::make_(counting_)?mock(_engine)?\("
    r"|Engine::Engine\(piano::a830::Backend\)|::create_if_enabled\(piano::a830::Backend\)")


def symbols(path):
    raw = subprocess.check_output(["xcrun", "nm", "-j", path], text=True)
    return sorted({line for line in subprocess.check_output(["xcrun", "c++filt"], input=raw, text=True).splitlines()
                   if TEST_ONLY.search(line)})


product, test_library = sys.argv[1:]
missing = [name for name in ("MockTransport", "streamwalk", "::make_mock(", "Engine::Engine(piano::a830::Backend)")
           if not any(name in symbol for symbol in symbols(test_library))]
if missing:
    raise SystemExit(f"the test library lacks {missing}: this check no longer knows the names")
if found := symbols(product):
    raise SystemExit(f"{len(found)} test-backend symbols in the product library:\n" + "\n".join(found[:20]))
print("no test backend in the product library")
