#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Source mutants of the draw-state dirty rules for test_draw_state_mutants.sh.

    draw_state_mutants.py count          prints how many mutants there are
    draw_state_mutants.py list           prints "index<TAB>source file<TAB>name" per mutant
    draw_state_mutants.py apply SRC NAME prints the mutated SRC on stdout

Each mutant drops one dirty bit of DrawStream's draw-state groups (the pipeline's static
registers, the ROP state) or the static/per-draw split of DirectGraphicsPipeline::emit. The
test script builds the render test against every mutant and fails if one still passes the
draw-state-groups and brsp-fbf-sp-invalidation scenarios (the second pins the per-draw
bindless bases, which the first leaves out as transient addresses). A mutant whose text is not found exactly once is an error, so a
refactor cannot silently empty the list. The ROP state comparison itself (rop::same_state)
is pinned field by field by rop/test_rop.sh.

Not listed, because no input reaches them today: the clobber rule (RegisterShadow::set marks a
group whose register another source changes) and the claim of deduplicated writes. owns()
keeps every register that two sources emit to one of them, so no other source writes a
pipeline-static or ROP register; the rules keep a skip exact if that ever changes. The stream
start rule (emitted_groups_) is equivalent for real draws: no draw has the all-default key.
Dropping the pipeline from StaticKey is equivalent inside one child IB: its pipelines all render
the same pass (sample count, attachments), and the vertex and fragment binary addresses already
tell their programs and linkage apart; the pipeline stays in the key so that no such argument is
needed. Forgetting the last key or ROP state only re-emits (the shadow then deduplicates): not a
dirty bit dropped, so not a mutant here.
"""
import sys

E = "render/DirectRenderEngine.cpp"
G = "gfx/DirectGraphicsPipeline.cpp"
# name, source file, old, new
MUTANTS = [
    ("a new pipeline key keeps the static registers", E,
     "const bool statics = group_dirty(kPipelineStatics) || key != pipeline_key_;",
     "const bool statics = group_dirty(kPipelineStatics);"),
    ("a changed ROP state keeps the ROP registers", E,
     "if (!group_dirty(kRopState) && rop::same_state(state, rop_state_))",
     "if (!group_dirty(kRopState))"),
    ("the bindless bases are static", G,
     "    heap(0, vs.bindless_tex || vs.bindless_samp, vertex.descriptors);\n"
     "    heap(1, fs && (fs->bindless_tex || fs->bindless_samp), fragment.descriptors);\n",
     "    if (emit_statics) {\n"
     "    heap(0, vs.bindless_tex || vs.bindless_samp, vertex.descriptors);\n"
     "    heap(1, fs && (fs->bindless_tex || fs->bindless_samp), fragment.descriptors);\n    }\n"),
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
