#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Source mutants of a render chunk's access record for test_oversize_draw_mutants.sh.

    oversize_draw_mutants.py count          prints how many mutants there are
    oversize_draw_mutants.py list           prints "index<TAB>source file<TAB>name" per mutant
    oversize_draw_mutants.py apply SRC NAME prints the mutated SRC on stdout

Each mutant breaks one rule of the SubmitPins access record that a draw with more accesses
than entries depends on: the retry of a lone draw (DirectRenderEngine.cpp), the record
itself and the submit line that names it (Device::finish_chunk and Device::execute in
DirectRenderTransport.cpp) and what the mock kernel takes (DirectRenderMock.cpp). The test
script builds the render test against every mutant and fails if one still passes: a
survivor is a rule oversize-draw does not pin. A mutant whose text is not found exactly
once is an error, so a refactor cannot silently empty the list.
"""
import sys

# name, source file, old, new
MUTANTS = [
    ("lone draw not retried",
     "DirectRenderEngine.cpp",
     "trailing_barrier, true)) {",
     "trailing_barrier, false)) {"),
    ("split chunks not retried with a trimmed record",
     "DirectRenderEngine.cpp",
     "visibility, chunk_trailing, true))",
     "visibility, chunk_trailing, false))"),
    ("first capacity check refuses a trimmed chunk",
     "DirectRenderEngine.cpp",
     "if (!trim && chunk.accesses.size() >= device.manifest_capacity())",
     "if (chunk.accesses.size() >= device.manifest_capacity())"),
    ("last capacity check refuses a trimmed chunk",
     "DirectRenderEngine.cpp",
     "if (!trim && chunk.accesses.size() + 1 > device.manifest_capacity())",
     "if (chunk.accesses.size() + 1 > device.manifest_capacity())"),
    ("record keeps its order and is cut",
     "DirectRenderTransport.cpp",
     "const bool trim = chunk.accesses.size() > capacity;",
     "const bool trim = false;"),
    ("reads that fit are left out",
     "DirectRenderTransport.cpp",
     "    if (trim)\n        name(true);\n    name(false);\n",
     "    if (trim)\n        name(true);\n    else\n        name(false);\n"),
    ("Complete stays set when a write did not fit",
     "DirectRenderTransport.cpp",
     "(named_writes == writes ? NativeAdrenoManifestFlagComplete : 0u)",
     "NativeAdrenoManifestFlagComplete"),
    ("Complete is never set",
     "DirectRenderTransport.cpp",
     "(named_writes == writes ? NativeAdrenoManifestFlagComplete : 0u)",
     "0u"),
    ("mock kernel refuses a record without Complete",
     "DirectRenderMock.cpp",
     "(req.manifest_flags & ~uint32_t(NativeAdrenoManifestFlagKnownMask)))",
     "(req.manifest_flags & ~uint32_t(NativeAdrenoManifestFlagKnownMask)) ||\n"
     "            !(req.manifest_flags & NativeAdrenoManifestFlagComplete))"),
    ("mock kernel takes an unnamed object for nothing",
     "DirectRenderMock.cpp",
     "if (wire.access_count != limit && !incomplete)",
     "if (wire.access_count != limit || !incomplete)"),
    ("submit line names no record",
     "DirectRenderTransport.cpp",
     "if (chunk->wire.manifest_flags) {",
     "if (false) {"),
    ("submit line names the entries for the accesses",
     "DirectRenderTransport.cpp",
     "std::to_string(chunk->accesses.size());",
     "std::to_string(chunk->wire.access_count);"),
    ("submit line drops the incomplete mark",
     "DirectRenderTransport.cpp",
     "                        line += \" manifest_complete=0\";\n",
     "                        (void)0;\n"),
]


def main():
    if len(sys.argv) == 2 and sys.argv[1] == "count":
        print(len(MUTANTS))
        return 0
    if len(sys.argv) == 2 and sys.argv[1] == "list":
        for index, (name, source, _, _) in enumerate(MUTANTS):
            print(f"{index}\t{source}\t{name}")
        return 0
    if len(sys.argv) != 4 or sys.argv[1] != "apply":
        print(__doc__, file=sys.stderr)
        return 2
    _, _, source, name = sys.argv
    found = [mutant for mutant in MUTANTS if mutant[0] == name]
    if not found:
        print(f"unknown mutant {name!r}", file=sys.stderr)
        return 2
    _, _, old, new = found[0]
    with open(source, encoding="utf-8") as handle:
        text = handle.read()
    if text.count(old) != 1:
        print(f"{source}: mutant {name!r} text found {text.count(old)} times, want 1", file=sys.stderr)
        return 1
    sys.stdout.write(text.replace(old, new))
    return 0


if __name__ == "__main__":
    sys.exit(main())
