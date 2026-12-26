#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Source mutants of the command stream and of what a pass keeps for the next one, for
test_pass_merge_mutants.sh (same commands as pass_merge_mutants.py). Each one drops one rule of
ArenaWords, WordSteps, fold_batch_sync, EncodeScratch or DirectGraphicsPipeline::slots/prepare and must
fail the command-stream scenario of the render tests or the graphics tests.
"""
import sys

from pass_merge_mutants import main

T = "render/DirectRenderTransport.cpp"
E = "render/DirectRenderEngine.cpp"
P = "gfx/DirectGraphicsPipeline.cpp"
# name, source file, old, new
MUTANTS = [
    ("a stream that moves loses its words", T,
     "    std::memcpy(bo_->cpu, data_, size_ * sizeof(uint32_t));\n",
     ""),
    ("a stream that moves keeps its old place", T,
     "    if (!std::exchange(begin_, 0) && full.use_count() == 2) {\n",
     "    if (!begin_ && full.use_count() == 2) {\n"),
    ("the BO that a stream left stays charged", T,
     "        arena_.uncharged -= std::min(arena_.uncharged, full->mapped);\n",
     ""),
    ("the BO that a stream left stays with the arena", T,
     "        std::erase(arena_.bos, full);\n",
     ""),
    ("the bytes behind an IB are given away", T,
     "    bytes = std::max(size_ * sizeof(uint32_t), bytes);\n",
     "    bytes = size_ * sizeof(uint32_t);\n"),
    ("the next IB overwrites the last", T,
     "    stream.used = begin_ + bytes;\n",
     "    stream.used = begin_;\n"),
    ("nothing is learned", T,
     "        dev->word_steps.learn(word_class, std::min(words.extent, max_step));\n",
     "        ;\n"),
    ("one large command buffer sizes the next", T,
     "    return std::min(last.load(std::memory_order_relaxed), before.load(std::memory_order_relaxed));\n",
     "    return last.load(std::memory_order_relaxed);\n"),
    ("all command buffers are of one kind", T,
     "    return std::min(unsigned(std::bit_width(first_bytes / page)), kinds - 1);\n",
     "    return 0;\n"),
    ("a skipped head stays skipped", T,
     "    *head.header = skip_head ? head.skip : head.run;\n",
     "    if (skip_head)\n        *head.header = head.skip;\n"),
    ("a skipped tail stays skipped", T,
     "    *tail.header = skip_tail ? tail.skip : tail.run;\n",
     "    if (skip_tail)\n        *tail.header = tail.skip;\n"),
    ("a lone submission keeps the last batch's headers", T,
     "        fold_batch_sync(chunk, false, false);\n",
     ""),
    ("passes with other attachments are joined", T,
     "            if (next.batch_sync && std::ranges::equal(attachment_registers(*entries[index].commands, chunk),\n"
     "                                                      attachment_registers(*entries[index + 1].commands, next))) {\n",
     "            if (next.batch_sync) {\n"),
    ("the scratch memory keeps the pass's draws", E,
     "            scan.reset();\n",
     "            (void)scan;\n"),
    ("the scratch memory keeps the pass's surfaces", E,
     "        static_cast<DrawFacts&>(*this) = {};\n        variant.reset();\n        accesses.clear();\n",
     "        static_cast<DrawFacts&>(*this) = {};\n        variant.reset();\n"),
    ("the scratch memory keeps the pass's facts", E,
     "        static_cast<DrawFacts&>(*this) = {};\n        variant.reset();\n",
     "        variant.reset();\n"),
    ("an upload keeps the last one's descriptors", P,
     "    upload.descriptors.clear();\n",
     ""),
    ("an upload keeps the last one's null images", P,
     "    upload.null_images.clear();\n",
     ""),
    ("an upload keeps the last one's views", P,
     "    upload.linear_views.clear();\n",
     ""),
    ("an upload keeps the last one's words", P,
     "    upload.data.assign(align(gfx_data_words(impl_->native.get(), index), 4), 0);\n",
     "    upload.data.resize(align(gfx_data_words(impl_->native.get(), index), 4));\n"),
    ("an upload keeps the last one's root", P,
     "    upload.root_dword = upload.status_dword = UINT32_MAX;\n",
     ""),
    ("the texture slots of a stage are not named", P,
     "            add(slots.textures, resource.texture, GFX_TEXTURE_SLOTS);\n        if (storage)\n",
     "            ;\n        if (storage)\n"),
    ("the sampler slots of a stage are not named", P,
     "            add(slots.samplers, resource.sampler, GFX_SAMPLER_SLOTS);\n",
     "            ;\n"),
    ("the buffer slots of a stage are not named", P,
     "    StageSlots slots{.buffers = stage.bindings};\n",
     "    StageSlots slots;\n"),
    ("dynamic strides are not named", P,
     "add(slots.vertex_strides, word.slot, GFX_BUFFER_SLOTS); break;",
     "break;"),
]

if __name__ == "__main__":
    sys.exit(main(MUTANTS))
