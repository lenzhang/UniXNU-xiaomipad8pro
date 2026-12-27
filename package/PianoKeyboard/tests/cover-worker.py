# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host linkage for the composed keyboard worker and TLMM dispatcher, or a base export."""
from pathlib import Path
import subprocess
import sys
import tempfile

tests = Path(__file__).resolve().parent
driver = Path(sys.argv[1]) if len(sys.argv) > 1 else tests.parent
source = (driver / "PianoKeyboard.cpp").read_text()
irq = (driver.parent / "common/PianoIrq.h").read_text()
code = (tests / "cover_worker.cpp.in").read_text()


def cut(begin, end, text=source):
    start = text.index(begin)
    return text[start:text.index(end, start)]


def method(name):
    start = source.index(" PianoKeyboard::" + name + "(")
    return source[source.rindex("\n", 0, start):source.index("\n}", start)+2] + "\n"


old = 'CoverIrq fIrq' not in source
code = code.replace("@WAIT@", cut("inline uint32_t generation(", "// One GIC SPI", irq))
code = code.replace("@SUMMARY@", cut("constexpr uint32_t kMagic", "// The table, found", irq))
code = code.replace("@PIN@", cut("struct Pin {", "}  // namespace tlmm", irq))
code = code.replace("@FIELDS@", cut("  Backlight fBacklight;", "  static void threadMain("))
code = code.replace("@WAITDECL@", cut("  bool waitForEdge(" if old else "  void waitForEdge(", "  void surveyHall();"))
names = ["armIrq", "armHallEdge", "pollHall", "acceptHall", "hallOnly", "serve", "readFrame", "coverAttached",
         "waitForEdge", "kickServe", "readDisplay", "displayInterest", "applyCover", "sleepPark", "blank", "unblank"]
if not old:
    names.extend(["panelPublished", "hallChangedOnArm"])
    code = '#include <cstddef>\n#define SHARED_SLOT\n' + code
code = code.replace("@METHODS@", "".join(method(n) for n in names))
code = code.replace("@ATTACH@", cut("  int attached = -1;", "  } else if (v == Vendor::accel)"))
with tempfile.TemporaryDirectory(dir=".") as tmp:
    binary = Path(tmp) / "cover"
    subprocess.run(["nice", "-n", "19", "clang++", "-std=c++20", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-I", driver,
                    "-x", "c++", "-", "-o", binary], input=code, text=True, check=True)
    sys.exit(subprocess.call(["nice", "-n", "19", binary]))
