# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Extract the production PAS path for a host build with IOKit adapters."""

import json
from pathlib import Path
import sys

path = Path(sys.argv[1])
source = path.read_text()
for start, end in (
    ("void say(const char *fmt", "void fail("),
    ("bool begin(int step", "void note("),
    ("bool readCmdDb(", "}"),
    ("bool soccpProxy(", "// SMP2P with the SoCCP"),
    ("const Sm8750RpmhIo kAdspIccIo", "// ---- secure world calls"),
    ("template <typename F> bool secure(", "bool shutdownPas("),
    ("int startImageHeld(", "int startImage("),
    ('extern "C" const char *piano_adsp_stage_name(', "}"),
):
    first = source.index("\n" + start) + 1
    last = source.index("\n" + end, first)
    if end == "}":
        last += 2
    line = source.count("\n", 0, first) + 1
    print(f"#line {line} {json.dumps(str(path))}")
    print(source[first:last])

# Run the DSP thread from the SoCCP startup call through its real waits.
print("void runSoccpThread(bool dsp) {")
first = source.index("    startSoccp(dsp);")
print(source[first:source.index("\n}", first) + 2])
