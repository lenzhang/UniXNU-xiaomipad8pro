/* SPDX-License-Identifier: MIT */
#pragma once

// Stream-start register state (W-136 follow-up B: cross-process register state).
//
// The kernel keeps no 3D register state per client. On a change of client its
// ring prologue resets the CP's timestamps, resource table and BR/BV counters
// (CP_RESET_CONTEXT_STATE 0xf, NativeAdrenoRing.cpp emitPrologue), as Linux's
// a6xx_set_pagetable does, and nothing else; there is no save / restore. A
// register a command stream does not write before a draw therefore holds what
// the last writer left in it: another process, the compositor, another build
// of this library. Turnip answers this by writing a static block at the start
// of every primary command buffer (tu_init_hw -> tu6_init_static_regs,
// tu_cmd_buffer.cc:2466-2506 and 4533 at ede73731) and freedreno at the start
// of every batch ("don't rely on previous state, there could have been a
// context switch between ioctls", fd6_emit.cc:1086-1089).
//
// stream_state() is that block for A830, value for value: tu6_init_static_regs
// for CHIP == A8XX with A830's props and its a8xx_base_raw_magic_regs, plus
// tu_init_hw_rp. Turnip also writes, per pipeline, registers whose value is
// the same for every pipeline Metal can build (no multiview, no conservative
// rasterization, no shading-rate attachment, no programmable sample
// locations); this engine never wrote them, so they are written here once per
// stream with the value Turnip writes for such a pipeline. Every entry names
// the reference line it copies.
//
// Turnip runs tu_init_hw for every primary command buffer. Here the block
// starts every stream that reads its registers: each render pass's primary
// (build_chunk) and the compute preamble (pm4.cpp build_preamble; compute
// reads TPL1_MODE_CNTL and the SP mode registers). Blit batches and the
// staging / UBWC copies run only the 2D engine (CP_BLIT), which reads none of
// the block's registers; their stream grammar (decode_blit_stream, and the
// render mock's copy interpreter) admits no other register write. The block goes right after
// the stream's own thread selection. A pass primary (IB1) writes it on both CP
// threads (tu_init_hw selects CP_SET_THREAD_BOTH first) and then repeats its
// selection. The compute preamble writes it on BR alone, the thread compute
// runs on: it is an IB2, and a thread switch in a buffer that BV did not enter
// stops the ring (StreamWalk.hpp). Turnip's block is in IB1.

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace piano::a830::render {

enum class StreamStateGroup : uint8_t {
    Magic,            // a8xx_base_raw_magic_regs (freedreno_devices.py:1408-1435), tu_cmd_buffer.cc:2200-2233
    Static,           // the rest of tu6_init_static_regs<A8XX> and tu_init_hw_rp<A8XX>
    PipelineConstant, // per-pipeline Turnip writes whose value is fixed for every Metal pipeline
};

struct StreamStateRegister {
    uint32_t reg;
    uint32_t value;
    StreamStateGroup group;
    const char* name;
    const char* reference;   // Mesa ede73731 file:line the value is copied from
};

// One entry per register, in register order; the last value the reference
// leaves in the register.
std::span<const StreamStateRegister> stream_state();

// Appends the block alone, as runs of consecutive registers, for the threads already selected.
void append_stream_registers(std::vector<uint32_t>& words);

// Appends CP_THREAD_CONTROL(BOTH), the block as runs of consecutive registers,
// and then `restore` (the pass builder's own thread selection) to `words`.
void emit_stream_state(std::vector<uint32_t>& words, std::span<const uint32_t> restore);

} // namespace piano::a830::render
