# SPDX-License-Identifier: GPL-2.0-or-later
"""Compile the actual thread, handler, bus and park methods against a host PMIC."""
from pathlib import Path
import subprocess
import sys
import tempfile

tests = Path(__file__).resolve().parent
driver = Path(sys.argv[1]) if len(sys.argv) > 1 else tests.parent
source = (driver / "PianoInput.cpp").read_text()
model = (tests / "pmic_irq_host.cpp").read_text()


def section(begin, end):
    start = source.index(begin)
    return source[start:source.index(end, start)]


code = (tests / "key_worker.cpp.in").read_text()
code = code.replace("@MODEL@", model[model.index("struct Model"):model.index("static void testLevelProof")])
code = code.replace("@BUS@", section("const char *resultName(ReadResult", "}  // namespace"))
code = code.replace("@CLASS@", section("  int fPonApid", "  static bool eventServicePublished"))
code = code.replace("@METHODS@", section("bool PianoInput::attachIrq()", "// Stage 4:") +
                    section("void PianoInput::pollThread(", "// PianoPolicy's service") +
                    section("bool PianoInput::park()", "// docs/power.md"))
code = code.replace('__asm__ volatile("dsb sy" ::: "memory");', 'std::atomic_thread_fence(std::memory_order_seq_cst);')
with tempfile.TemporaryDirectory(dir=".") as tmp:
    binary = Path(tmp) / "keys"
    subprocess.run(["nice", "-n", "19", "clang++", "-std=c++20", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-I", driver,
                    "-x", "c++", "-", "-o", binary], input=code, text=True, check=True)
    sys.exit(subprocess.call(["nice", "-n", "19", binary]))
