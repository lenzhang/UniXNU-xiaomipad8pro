#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Source mutants of what a retired job hands to its completion, for test_pass_merge_mutants.sh
(same commands as pass_merge_mutants.py). Each one drops one rule of Device::hand_over_owners or
RenderCompletion::take_owners and must fail the retired-owners scenario.
"""
import sys

from pass_merge_mutants import main

T = "render/DirectRenderTransport.cpp"
H = "render/DirectRenderEngine.hpp"
# name, source file, old, new
MUTANTS = [
    ("a retired job keeps its owners", T,
     "        hand_over_owners(entry);\n",
     ""),
    ("the residency stays with the retired job", T,
     "        owners.residency = std::move(entry.residency);\n",
     "        ;\n"),
    ("the retired job keeps a reference to its ranges", T,
     "        memory.clear();\n",
     ""),
    ("a second job replaces the ranges of the first", T,
     "        owners.memory.insert(owners.memory.end(), memory.begin(), memory.end());\n",
     "        owners.memory = memory;\n"),
    ("an upload's ranges stay with its job", T,
     "    for (auto next = pending.begin(); !completion && next != pending.end(); ++next)\n",
     "    for (auto next = pending.end(); !completion && next != pending.end(); ++next)\n"),
    ("the completion keeps what its owner took", H,
     "    Owners take_owners() { return std::exchange(owners, {}); }\n",
     "    Owners take_owners() { return owners; }\n"),
]

if __name__ == "__main__":
    sys.exit(main(MUTANTS))
