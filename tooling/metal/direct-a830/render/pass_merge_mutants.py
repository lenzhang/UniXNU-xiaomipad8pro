#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Source mutants of render pass merging for test_pass_merge_mutants.sh.

    pass_merge_mutants.py count          prints how many mutants there are
    pass_merge_mutants.py list           prints "index<TAB>source file<TAB>name" per mutant
    pass_merge_mutants.py apply SRC NAME prints the mutated SRC on stdout

Each mutant drops one rule of DirectRenderEngine::can_stay_open / targets_match / merge or of
DirectGraphicsPipeline::may_store. Source files are relative to tooling/metal/direct-a830. The
test script builds the render test against every mutant and fails if one still passes the
pass-merging and maps-pass-trace scenarios. A mutant whose text is not found exactly once is
an error, so a refactor cannot silently empty the list.
"""
import sys

E = "render/DirectRenderEngine.cpp"
# name, source file, old, new
MUTANTS = [
    ("a later Clear merges", E,
     "            y->load != tiler::LoadAction::Clear;",
     "            true;"),
    ("an earlier resolve merges", E,
     "same_surface(x->backing, y->backing) && !resolves_into(*x) &&",
     "same_surface(x->backing, y->backing) &&"),
    ("other attachments merge", E,
     "match = x->format == y->format && same_surface(x->backing, y->backing) &&",
     "match = x->format == y->format &&"),
    ("another size merges", E,
     "bool match = a.width == b.width && a.height == b.height &&",
     "bool match ="),
    ("another render area merges", E,
     "        a.render_area.has_value() == b.render_area.has_value() &&\n",
     "        true ||\n"),
    ("another attachment set merges", E,
     "            match = !x && !y;",
     "            match = true;"),
    ("a resolving pass stays open", E,
     "        open = open && (!attachment || !resolves_into(*attachment));",
     "        open = open && true;"),
    ("a trailing barrier stays open", E,
     "    bool open = encoder.visibility_queries_.empty() && !encoder.pending_barrier_scope_;",
     "    bool open = encoder.visibility_queries_.empty();"),
    ("an open pass keeps its queries open", E,
     "    bool open = encoder.visibility_queries_.empty() && !encoder.pending_barrier_scope_;",
     "    bool open = !encoder.pending_barrier_scope_;"),
    ("a storing pass stays open", E,
     "    open = open && std::ranges::none_of(encoder.draws_, [](const Draw& draw) { return may_store(draw.pipeline.pipeline_); });",
     "    open = open && true;"),
    ("later queries merge", E,
     "    if (!next.visibility_queries_.empty() || (!draws.empty() && draws.front().barrier_before_scope) ||",
     "    if ((!draws.empty() && draws.front().barrier_before_scope) ||"),
    ("a barrier before the first later draw merges", E,
     "    if (!next.visibility_queries_.empty() || (!draws.empty() && draws.front().barrier_before_scope) ||",
     "    if (!next.visibility_queries_.empty() ||"),
    ("later shader stores merge", E,
     "            return may_store(draw.pipeline.pipeline_) || binds_attachment(next.pass_, draw);",
     "            return binds_attachment(next.pass_, draw);"),
    ("sampled attachment memory merges", E,
     "            if (texture && std::visit([&](const auto& sampled) { return aliases(sampled.storage); }, *texture))\n                return true;\n",
     ""),
    ("indices in attachment memory merge", E,
     "    return aliases(draw.index_buffer) || aliases(draw.indirect_args) || stage_aliases(draw.vertex) ||",
     "    return aliases(draw.indirect_args) || stage_aliases(draw.vertex) ||"),
    ("the merged pass keeps the earlier store", E,
     "        attachment->store = source->store;\n",
     ""),
    ("the merged pass keeps the earlier resolve target", E,
     "        attachment->resolve = source->resolve;\n",
     ""),
    ("written buffer slots do not store", "gfx/DirectGraphicsPipeline.cpp",
     "    if (stage.writes)\n        return true;\n    if (stage.no_memory_writes)",
     "    if (stage.no_memory_writes)"),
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
