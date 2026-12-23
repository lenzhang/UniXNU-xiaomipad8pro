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
     "actions = actions && y->load != tiler::LoadAction::Clear && actions_match(*x, *y);",
     "actions = actions && actions_match(*x, *y);"),
    ("attachment actions do not match", E,
     "actions = actions && y->load != tiler::LoadAction::Clear && actions_match(*x, *y);",
     "actions = actions && y->load != tiler::LoadAction::Clear;"),
    ("an earlier resolve is not repeated by the next pass", E,
     "        if (!resolves_plane(next, plane) ||\n"
     "            !same_surface(resolve_surface(into, plane), resolve_surface(next, plane)))\n"
     "            return false;",
     "        if (!same_surface(resolve_surface(into, plane), resolve_surface(next, plane)))\n"
     "            return false;"),
    ("another resolve target merges", E,
     "        if (!resolves_plane(next, plane) ||\n"
     "            !same_surface(resolve_surface(into, plane), resolve_surface(next, plane)))\n"
     "            return false;",
     "        if (!resolves_plane(next, plane))\n"
     "            return false;"),
    ("a packed resolve plane is ignored", E,
     "    return tiler::pass_detail::resolves(attachment.store) && (attachment.resolve_mask & (1u << plane)) != 0;",
     "    return tiler::pass_detail::resolves(attachment.store);"),
    ("a resolving pass cannot stay open", E,
     "    bool open = encoder.visibility_queries_.empty() && !encoder.pending_barrier_scope_;\n",
     "    bool open = encoder.visibility_queries_.empty() && !encoder.pending_barrier_scope_;\n"
     "    each_attachment(encoder.pass_, [&](const std::optional<Attachment>& a) { if (a) for (unsigned p = 0; p < attachment_planes(*a); ++p) open = open && !resolves_plane(*a, p); });\n"),
    ("other attachments merge", E,
     "        targets = targets && x->format == y->format && same_surface(x->backing, y->backing);",
     "        targets = targets && x->format == y->format;"),
    ("another size merges", E,
     "    bool targets = a.width == b.width && a.height == b.height &&",
     "    bool targets ="),
    ("another render area merges", E,
     "        a.render_area.has_value() == b.render_area.has_value() &&\n",
     "        true ||\n"),
    ("another attachment set merges", E,
     "            targets = targets && !x && !y;",
     "            targets = targets && true;"),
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
     "            return may_store(draw.pipeline.pipeline_) || binds_attachment(into.pass_, draw, true);",
     "            return binds_attachment(into.pass_, draw, true);"),
    ("sampled attachment memory merges", E,
     "            if (texture && std::visit([&](const auto& sampled) { return aliases(sampled.storage); }, *texture))\n                return true;\n",
     ""),
    ("indices in attachment memory merge", E,
     "    return aliases(draw.index_buffer) || aliases(draw.indirect_args) || stage_aliases(draw.vertex) ||",
     "    return aliases(draw.indirect_args) || stage_aliases(draw.vertex) ||"),
    ("the merged pass drops the earlier store", E,
     "        const bool stored = stores_plane(into, plane) || stores_plane(next, plane);",
     "        const bool stored = stores_plane(next, plane);"),
    ("the merged pass drops the later resolve target", E,
     "    into.resolve = next.resolve;\n",
     ""),
    ("written buffer slots do not store", "gfx/DirectGraphicsPipeline.cpp",
     "    if (stage.writes || writes_textures(stage.resources))\n        return true;\n    if (stage.no_memory_writes)",
     "    if (stage.no_memory_writes)"),
];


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
