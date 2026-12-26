#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Source mutants of the draw-state dirty rules for test_draw_state_mutants.sh.

    draw_state_mutants.py count          prints how many mutants there are
    draw_state_mutants.py list           prints "index<TAB>source file<TAB>name" per mutant
    draw_state_mutants.py apply SRC NAME prints the mutated SRC on stdout

Each mutant drops one input of DrawStream's draw-state groups (the pipeline's fixed registers, the
ROP state, the vertex fetch layout), one part of the key under which a finished block is found, or
one rule of the containers behind them (RegisterTable, FinishedStates, StateBlockWriter). The test
script builds the render test and the container test against every mutant and fails if one passes
register-table, draw-state-groups, state-blocks and private-scratch-ring. A mutant whose text is not
found exactly once is an error, so a refactor cannot silently empty the list. The comparisons
rop::same_fixed_state and same_draw_state are pinned field by field by rop/test_rop.sh.

Not listed, because the streams are equivalent: a race whose loser keeps its own block as well (it only
costs memory, up to the limit); a full pipeline list (it holds every key there is); forgetting the last
block or ROP state (the table then finds every register written already).
"""
import sys

E = "render/DirectRenderEngine.cpp"
T = "RegisterTable.hpp"
B = "StateBlock.hpp"
# name, source file, old, new
MUTANTS = [
    ("another pipeline state keeps the fixed registers", E,
     "const bool changed = group_dirty(kPipelineState) || &state != pipeline_state_ ||",
     "const bool changed = group_dirty(kPipelineState) ||"),
    ("moved shader memory keeps the old addresses", E,
     "            addresses != pipeline_addresses_;", "            false;"),
    ("a block's addresses are not filled in", E,
     "resolved_[word] = uint32_t(addresses[source]);", ""),
    ("a changed ROP state keeps the fixed registers", E,
     "const bool fixed = dirty || !rop::same_fixed_state(state, rop_state_);", "const bool fixed = dirty;"),
    ("a changed ROP state keeps the draw's registers", E,
     "const bool draw = dirty || !rop::same_draw_state(state, rop_state_);", "const bool draw = dirty;"),
    ("another vertex layout keeps the fetch registers", E,
     "if (group_dirty(kFetchState) || fetch.fixed != fetch_state_)", "if (group_dirty(kFetchState))"),
    ("a layout that is gone is remembered", E,
     "fetch_state_ = fetch.spare ? nullptr : fetch.fixed;", "fetch_state_ = fetch.fixed;"),
    ("the binning pass takes the rendering block", E, "return s.pass == pass && ", "return "),
    ("GMEM takes the sysmem block", E, "s.sysmem == sysmem_ && ", ""),
    ("another primitive restart takes the block", E, " && s.draw == draw;", ";"),
    ("the binning pass takes the rendering ROP state", E, "return s.binning == binning_ && ", "return "),
    ("any ROP state is found", E, "s.binning == binning_ && rop::same_fixed_state(s.state, state)",
     "s.binning == binning_"),
    ("another vertex layout is found", E,
     "return attribute == input.attribute && pipeline.layouts[attribute.buffer_index] == input.layout;",
     "return attribute.buffer_index == input.attribute.buffer_index;"),
    ("another step function is found", E,
     "return attribute == input.attribute && pipeline.layouts[attribute.buffer_index] == input.layout;",
     "return attribute == input.attribute;"),
    ("a write over another group's register is not noted", T,
     "clobbered_ |= Groups(old >> 32) & Groups(~(mark >> 32));", ""),
    ("a register of an earlier stream counts as noted", T, "            if (old >> 40 == stream_)\n", ""),
    ("a stream knows the registers of the one before", T, "if (++stream_ >> 24)", "if (stream_ >> 24)"),
    ("the stream number wraps onto old entries", T, "            entries_.fill(0);\n", ""),
    ("a command among finished packets is dropped", T, "if (!registers || write(", "if (registers && write("),
    ("a list without a limit", B, "if (head && head->position + 1 >= Capacity)", "if (false)"),
    ("a registers' producer filter keeps every register", B, "return !keep_ || keep_(", "return true || keep_("),
]


def main():
    if len(sys.argv) == 2 and sys.argv[1] == "count":
        print(len(MUTANTS))
        return 0
    if len(sys.argv) == 2 and sys.argv[1] == "list":
        for index, (name, path, _, _) in enumerate(MUTANTS):
            print("%d\t%s\t%s" % (index, path, name))
        return 0
    if len(sys.argv) == 4 and sys.argv[1] == "apply":
        with open(sys.argv[2], "r", encoding="utf-8") as source:
            text = source.read()
        for name, _, old, new in MUTANTS:
            if name == sys.argv[3]:
                if text.count(old) != 1:
                    print("mutant %s: its text appears %d times" % (name, text.count(old)), file=sys.stderr)
                    return 2
                sys.stdout.write(text.replace(old, new))
                return 0
        print("no mutant named %s" % sys.argv[3], file=sys.stderr)
        return 2
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main())
