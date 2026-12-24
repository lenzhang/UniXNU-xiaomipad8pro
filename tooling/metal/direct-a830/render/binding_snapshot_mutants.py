#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Source mutants of the render encoder's binding snapshots, for test_pass_merge_mutants.sh
(same commands as pass_merge_mutants.py). Each one drops one rule of RenderEncoder, DrawArray,
DirectRenderEngine::merge, the staged draws of encode_pass or piano_render_set_texture, and must
fail the binding-snapshots scenario.
"""
import sys

from pass_merge_mutants import main

E = "render/DirectRenderEngine.cpp"
H = "render/DirectRenderEngine.hpp"
C = "render/DirectRenderC.cpp"
# name, source file, old, new
MUTANTS = [
    ("a changed binding keeps the frozen snapshot", H,
     "        state_.bindings(stage) = nullptr;\n",
     ""),
    ("every draw takes its own snapshot", E,
     "    if (!snapshot)\n        snapshot = arena_.make<StageResources>(current);\n",
     "    snapshot = arena_.make<StageResources>(current);\n    if (!snapshot)\n        ;\n"),
    ("a merge leaves the later pass memory behind", E,
     "    adopted.push_back(std::move(next.arena_));\n",
     ""),
    ("a merge leaves the adopted pass memory behind", E,
     "    std::ranges::move(next.adopted_, std::back_inserter(adopted));\n",
     ""),
    ("a merged encoder keeps bindings into the memory it gave away", E,
     "    next.change(RenderStage::Vertex) = {};\n    next.change(RenderStage::Fragment) = {};\n",
     ""),
    ("a staged texture is written into the shared snapshot", E,
     "            own = arena.make<StageResources>(input[draw].bindings(stage));\n",
     "            own = const_cast<StageResources*>(&input[draw].bindings(stage));\n"),
    ("the next draw reuses the staged snapshot of the draw before", E,
     "        if (std::exchange(at_, draw) != draw)\n            own_ = {};\n",
     ""),
    ("a texture rebind ignores the description", C,
     "same_description(*described[slot], *desc) &&",
     "true &&"),
    ("a texture rebind ignores the last description field", C,
     "                        sizeof(a) - scalars);",
     "                        sizeof(a) - scalars - 4);"),
    ("a texture rebind ignores the memory", C,
     " &&\n            std::get<SampledTexture>(*bound).storage == storage)",
     ")"),
    ("a texture rebind compares addresses, not leases", C,
     "std::get<SampledTexture>(*bound).storage == storage)",
     "std::get<SampledTexture>(*bound).storage.buffer.gpu_address() == storage.buffer.gpu_address() &&\n"
     "            std::get<SampledTexture>(*bound).storage.offset == storage.offset &&\n"
     "            std::get<SampledTexture>(*bound).storage.length == storage.length)"),
    ("a texture rebind compares handle addresses", C,
     "std::get<SampledTexture>(*bound).storage == storage)",
     "described[slot]->memory.buffer == desc->memory.buffer)"),
    ("a texel buffer keeps the texture's description", C,
     "        encoder->described[size_t(stage)][slot] = nullptr;\n",
     ""),
    ("the encoder's block comes from malloc", C,
     "        void* block = PassArena::take_block(bytes, fresh);\n",
     "        void* block = PassArena::take_block(bytes, fresh);\n        fresh = true;\n"),
]

if __name__ == "__main__":
    sys.exit(main(MUTANTS))
