#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Source mutants of render pass continuation in the frontend, for test_pass_merge_frontend_mutants.sh.

    pass_merge_frontend_mutants.py count          prints how many mutants there are
    pass_merge_frontend_mutants.py list           prints "index<TAB>source file<TAB>name<TAB>bundle case" per mutant
    pass_merge_frontend_mutants.py apply SRC NAME prints the mutated SRC on stdout

Each mutant drops one rule that keeps the boundary between two render encoders: the adjacency and
fence checks of endRenderEncoder:link: and the attachment-read checks that end an open pass before a
replay reads its attachments' storage. Source files are relative to tooling/metal/c179/direct. The
named bundle host case must fail against every mutant. A mutant whose text is not found exactly once
is an error, so a refactor cannot silently empty the list.
"""
import sys

C = "DirectCommands.inc"
A = "DirectArguments.inc"
CASE = "dm-126-render-pass-merge"
# name, source file, old, new, bundle case
MUTANTS = [
    ("a fence between passes continues the pass", C,
     "_lastRenderTask + 1 == _tasks.count && _fenceEncoder < _lastRenderEncoder",
     "_lastRenderTask + 1 == _tasks.count", CASE),
    ("a task between passes continues the pass", C,
     "_lastRenderTask + 1 == _tasks.count && _fenceEncoder < _lastRenderEncoder",
     "_fenceEncoder < _lastRenderEncoder", CASE),
    ("an argument-declared alias of the attachment continues the pass", A,
     "    readsAttachment = readsAttachment || directOverlapsAny(attachmentRanges, range);\n"
     "    NSArray<NSMutableSet*>* declared",
     "    NSArray<NSMutableSet*>* declared", CASE),
    ("a bound buffer on the attachment's host pages continues the pass", "DirectRender.inc",
     "        [self.commandBuffer trackRange:range write:true];\n"
     "        readsAttachment = readsAttachment || directOverlapsAny(attachmentRanges, range);\n",
     "        [self.commandBuffer trackRange:range write:true];\n", CASE),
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
