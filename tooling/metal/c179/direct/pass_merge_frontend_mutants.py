#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Source mutants of render pass continuation in the frontend, for test_pass_merge_frontend_mutants.sh.

    pass_merge_frontend_mutants.py count          prints how many mutants there are
    pass_merge_frontend_mutants.py list           prints "index<TAB>source file<TAB>name<TAB>bundle case" per mutant
    pass_merge_frontend_mutants.py apply SRC NAME prints the mutated SRC on stdout

Each mutant drops one rule that keeps the boundary between two render encoders (the adjacency and
fence-wait checks of endRenderEncoder:link: and the attachment-read checks that end an open pass before
a replay reads its attachments' storage) or adds a boundary the Maps frame must not have, and the
worker's drain before a CPU task, which a pattern fill after a direct indexed draw relies on. The last three
break the display hold rule of commitAndWaitUntilSubmitted (W-180). Source files are relative to tooling/metal/c179/direct. The
named bundle host case must fail against every mutant. A mutant whose text is not found exactly once
is an error, so a refactor cannot silently empty the list.
"""
import sys

C = "DirectCommands.inc"
A = "DirectArguments.inc"
CASE = "dm-126-render-pass-merge"
# name, source file, old, new, bundle case
MUTANTS = [
    ("a wait for another command buffer's fence continues the pass", C,
     "} else if (previous && _fenceBoundaryEncoder > _lastRenderEncoder) {",
     "} else if (false) {", CASE),
    ("a task between passes continues the pass", C,
     "if (previous && _lastRenderTask + 1 != _tasks.count) {",
     "if (false) {", CASE),
    ("a wait in the first pass ends it (over-strict boundary)", C,
     "} else if (previous && _fenceBoundaryEncoder > _lastRenderEncoder) {",
     "} else if (previous && _fenceBoundaryEncoder >= _lastRenderEncoder) {", CASE),
    ("a fence update ends the pass (the 92 rule Maps never merged under)", C,
     "        use.updateEncoder = _encoderIndex;\n    }\n",
     "        use.updateEncoder = _encoderIndex;\n        _fenceBoundaryEncoder = _encoderIndex;\n    }\n",
     "dm-187-maps-frame-shape"),
    ("the worker runs a CPU task (a pattern fill) without draining the render work", C,
     "                        directDrainPendingRender(DirectDrainWhy::task);\n",
     "", "dm-128-fill-in-draw-command-buffer+hold"),
    ("an argument-declared alias of the attachment continues the pass", A,
     "    readsAttachment = readsAttachment || directOverlapsAny(attachmentRanges, range);\n"
     "    NSArray<NSMutableSet*>* declared",
     "    NSArray<NSMutableSet*>* declared", CASE),
    ("a bound buffer on the attachment's host pages continues the pass", "DirectRender.inc",
     "        [self.commandBuffer trackRange:range write:true];\n"
     "        readsAttachment = readsAttachment || directOverlapsAny(attachmentRanges, range);\n",
     "        [self.commandBuffer trackRange:range write:true];\n", CASE),
    ("a client asks for a display hold at every submit", C,
     "if (!_displayHold && !gDirectHoldNotPrivileged.load(std::memory_order_relaxed)) {",
     "if (!_displayHold) {", "dm-196-refused-display-hold"),
    ("any refused display hold ends the requests", C,
     "else if (status == kIOReturnNotPrivileged)",
     "else", "dm-196-refused-display-hold"),
    ("a submit without a display hold does not wait", C,
     "            waitForSubmission = _displayHold == 0;\n",
     "            waitForSubmission = false;\n", "dm-33-submit-wait-queue-gating"),
]


def main(argv):
    if len(argv) == 2 and argv[1] == "count":
        print(len(MUTANTS))
        return 0
    if len(argv) == 2 and argv[1] == "list":
        for i, (name, path, _, _, case) in enumerate(MUTANTS):
            print(f"{i}\t{path}\t{name}\t{case}")
        return 0
    if len(argv) == 4 and argv[1] == "apply":
        source, wanted = argv[2], argv[3]
        text = open(source).read()
        for name, _, old, new, _ in MUTANTS:
            if name == wanted:
                if text.count(old) != 1:
                    return 1
                sys.stdout.write(text.replace(old, new))
                return 0
        return 1
    print(__doc__, file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
