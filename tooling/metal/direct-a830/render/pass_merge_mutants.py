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
     "    return tiler::pass_detail::resolves(attachment.store) &&\n"
     "        ((attachment.resolve_mask & (1u << plane)) != 0 ||\n"
     "         (plane == 1 && bool(attachment.stencil_resolve.storage.buffer)));\n",
     "    return tiler::pass_detail::resolves(attachment.store);\n"),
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
     "    open = open && std::ranges::none_of(encoder.draws(), [](const Draw& draw) { return may_store(draw.pipeline.pipeline_); });",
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
     "                texture && std::visit([&](const auto& sampled) { return aliases(sampled.storage); }, *texture))",
     "                texture && false)"),
    ("indices in attachment memory merge", E,
     "    return aliases(draw.index_buffer) || aliases(draw.indirect_args) || stage_aliases(*draw.vertex) ||",
     "    return aliases(draw.indirect_args) || stage_aliases(*draw.vertex) ||"),
    ("the merged pass drops the earlier store", E,
     "        const bool stored = stores_plane(into, plane) || stores_plane(next, plane);",
     "        const bool stored = stores_plane(next, plane);"),
    ("the merged pass drops the later resolve target", E,
     "    into.resolve = next.resolve;\n",
     ""),
    ("written buffer slots do not store", "gfx/DirectGraphicsPipeline.cpp",
     "    if (stage.writes || writes_textures(stage.resources))\n        return true;\n    if (stage.no_memory_writes)",
     "    if (stage.no_memory_writes)"),
    # Resolve-surface identity: every same_surface field compared on resolve destinations.
    ("resolve surface BO is ignored", E,
     "    return a.buffer.gpu_address() == b.buffer.gpu_address() && a.offset == b.offset && a.length == b.length;\n",
     "    return a.offset == b.offset && a.length == b.length;\n"),
    ("resolve surface offset is ignored", E,
     "    return a.buffer.gpu_address() == b.buffer.gpu_address() && a.offset == b.offset && a.length == b.length;\n",
     "    return a.buffer.gpu_address() == b.buffer.gpu_address() && a.length == b.length;\n"),
    ("resolve surface length is ignored", E,
     "    return a.buffer.gpu_address() == b.buffer.gpu_address() && a.offset == b.offset && a.length == b.length;\n",
     "    return a.buffer.gpu_address() == b.buffer.gpu_address() && a.offset == b.offset;\n"),
    ("resolve row pitch is ignored", E,
     " || a.row_pitch != b.row_pitch",
     ""),
    ("resolve layer stride is ignored", E,
     " || a.layer_stride != b.layer_stride",
     ""),
    ("resolve tiling is ignored", E,
     "a.tiled != b.tiled || a.layer_bytes != b.layer_bytes",
     "a.layer_bytes != b.layer_bytes"),
    ("resolve layer extent is ignored", E,
     " || a.layer_bytes != b.layer_bytes",
     ""),
    ("resolve flags presence is ignored", E,
     " || a.flags.has_value() != b.flags.has_value()",
     ""),
    ("resolve flags BO is ignored", E,
     "same_view(a.flags->storage, b.flags->storage)",
     "(a.flags->storage.offset == b.flags->storage.offset && a.flags->storage.length == b.flags->storage.length)"),
    ("resolve flags offset is ignored", E,
     "same_view(a.flags->storage, b.flags->storage)",
     "(a.flags->storage.buffer.gpu_address() == b.flags->storage.buffer.gpu_address() && "
     "a.flags->storage.length == b.flags->storage.length)"),
    ("resolve flags length is ignored", E,
     "same_view(a.flags->storage, b.flags->storage)",
     "(a.flags->storage.buffer.gpu_address() == b.flags->storage.buffer.gpu_address() && "
     "a.flags->storage.offset == b.flags->storage.offset)"),
    ("resolve flags view is ignored", E,
     "same_view(a.flags->storage, b.flags->storage) && ",
     ""),
    ("resolve flags row pitch is ignored", E,
     " && a.flags->row_pitch == b.flags->row_pitch",
     ""),
    ("resolve flags layer stride is ignored", E,
     "a.flags->row_pitch == b.flags->row_pitch &&\n"
     "                        a.flags->layer_stride == b.flags->layer_stride",
     "a.flags->row_pitch == b.flags->row_pitch"),
    # A later draw that binds an earlier resolve target (or its flag plane).
    ("later draws may bind an earlier resolve target", E,
     "            return may_store(draw.pipeline.pipeline_) || binds_attachment(into.pass_, draw, true);",
     "            return may_store(draw.pipeline.pipeline_) || binds_attachment(into.pass_, draw);"),
    ("earlier resolve targets are not checked", E,
     "            if (!resolve_targets)\n                continue;\n",
     "            continue;\n"),
    ("resolve target memory is not checked", E,
     "                if (overlap(bound, range(surface.storage)) ||\n"
     "                    (surface.flags && overlap(bound, range(surface.flags->storage))))\n"
     "                    return true;\n",
     "                if (surface.flags && overlap(bound, range(surface.flags->storage)))\n"
     "                    return true;\n"),
    ("resolve target flags are not checked", E,
     "                if (overlap(bound, range(surface.storage)) ||\n"
     "                    (surface.flags && overlap(bound, range(surface.flags->storage))))\n"
     "                    return true;\n",
     "                if (overlap(bound, range(surface.storage)))\n"
     "                    return true;\n"),
    # Packed Z24S8 resolve and store planes.
    ("a packed separate stencil resolve is ignored", E,
     "        ((attachment.resolve_mask & (1u << plane)) != 0 ||\n"
     "         (plane == 1 && bool(attachment.stencil_resolve.storage.buffer)));\n",
     "        ((attachment.resolve_mask & (1u << plane)) != 0);\n"),
    ("a packed resolve surface ignores the separate stencil destination", E,
     "    return attachment.stencil_resolve.storage.buffer ? attachment.stencil_resolve : attachment.resolve;\n",
     "    return attachment.resolve;\n"),
    ("an earlier second resolve plane is not repeated", E,
     "    for (unsigned plane = 0; plane < attachment_planes(into); ++plane) {",
     "    for (unsigned plane = 0; plane < 1u; ++plane) {"),
    ("the merged pass drops the later stencil resolve target", E,
     "    into.stencil_resolve = next.stencil_resolve;\n",
     ""),
    ("the merged pass keeps the earlier resolve mask", E,
     "    into.resolve_mask = next.resolve_mask;\n",
     ""),
    ("a packed store plane is ignored", E,
     "    return !packed_planes(attachment) ? plane == 0 : (attachment.store_mask & (1u << plane)) != 0;",
     "    return !packed_planes(attachment) ? plane == 0 : true;"),
    # The merged pass's union of store and resolve bits.
    ("the merged pass drops the later resolve bit", E,
     "        resolve = resolve || resolves_plane(next, plane);\n",
     ""),
    ("the merged pass drops the union store mask", E,
     "        into.store_mask = uint8_t(store_mask);\n",
     "        into.store_mask = next.store_mask;\n"),
    ("a stored plane is left out of the union store mask", E,
     "        if (stored)\n            store_mask |= 1u << plane;\n",
     "        if (stored)\n            store_mask |= 0u;\n"),
];


def main(mutants=MUTANTS):
    if len(sys.argv) == 2 and sys.argv[1] == "count":
        print(len(mutants))
        return 0
    if len(sys.argv) == 2 and sys.argv[1] == "list":
        for index, (name, source, _, _) in enumerate(mutants):
            print(f"{index}\t{source}\t{name}")
        return 0
    if len(sys.argv) != 4 or sys.argv[1] != "apply":
        print(__doc__, file=sys.stderr)
        return 2
    _, _, source, name = sys.argv
    found = [mutant for mutant in mutants if mutant[0] == name]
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
