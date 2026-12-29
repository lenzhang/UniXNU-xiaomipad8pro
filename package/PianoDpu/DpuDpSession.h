// SPDX-License-Identifier: GPL-2.0-or-later
// The DisplayPort service's head on the external output: the order the link, the output and the shared clocks go up and down in.
// Output: bool ready(), bool acquire(timing) (the shared clock and bandwidth), bool start(generation, timing), void stop(),
// uint32_t frames(), bool release().
#pragma once
#include "DpuDpScanout.h"

namespace pianodpu::dp {

// Callbacks are borrowed up to disconnect acknowledgement. The port
// service serializes link reconfiguration with the output's start and stop.
struct Source {
  void *context;
  bool (*current)(void *, uint64_t);
  bool (*configure)(void *);   // the pixel clock and the stream's words of the connection's timing
  bool (*video)(void *);
  bool (*idle)(void *);
  bool (*unconfigure)(void *);
};

// The caller serializes.
template <class Output>
class Session {
  using Result = pianodpd::Result;
  using Head = pianodpd::Head;
  using HeadMode = pianodpd::HeadMode;
  using HeadModes = pianodpd::HeadModes;

 public:
  explicit Session(Output &o) : output(o) {}
  bool owned() const { return state != State::free; }

  Result connect(uint64_t generation, const Connection &c, const Source &from)
  {
    if (owned() || !output.ready()) return Result::busy;
    if (!generation || !from.current(from.context, generation)) return Result::stale;
    const external::Timing t = external::timing(c.mode, c.dsc);
    if (!external::mixers(t, t.dsc.slices != 0)) return Result::mode;
    source = from;
    state = State::partial;
    epoch = generation;
    // The timing engine starts on a running pixel clock with the controller already sending (Linux msm_dp_display_atomic_enable,
    // then the encoder's enable).
    if (!output.acquire(t)) return down(Result::backend);
    configured = true;
    if (!source.configure(source.context)) return down(stillCurrent() ? Result::backend : Result::stale);
    video = true;
    if (!source.video(source.context) || !output.start(epoch, t)) return down(stillCurrent() ? Result::backend : Result::stale);
    started = true;
    info = {epoch, c.sink, c.mode, c.timingId ? c.timingId : pianodp::kFirstExternalTimingId, output.frames()};
    modes = c.headModes;
    modes.count = !c.headModes.list ? 0 : modes.count < pianodp::kMaxExternalTimingModes ? modes.count : pianodp::kMaxExternalTimingModes;
    for (uint32_t i = 0; i < modes.count; ++i) list[i] = c.headModes.list[i];
    state = State::online;
    return Result::ok;
  }

  // The link stops sending, then the timing engine at a frame's end, then the pixel clock, then the shared clock and bandwidth. Held:
  // the clocks did not go down; what is left is tried again by the next call.
  Result disconnect(uint64_t generation)
  {
    if (!owned()) return Result::ok;
    if (generation != epoch) return Result::stale;
    return down(Result::ok);
  }

  // The sink is gone, or stays without a picture. Only between a disconnect and the next connect.
  void withdraw()
  {
    if (owned()) return;
    info = {};
    modes = {};
  }

  Head head()
  {
    if (state == State::online && !stillCurrent()) state = State::partial;
    Head h = info;
    h.dark = state != State::online;
    if (!h.dark) h.frame = output.frames();
    return h;
  }

  HeadModes headModes(HeadMode *out) const
  {
    if (!out || !info.generation) return {};
    HeadModes copy = modes;
    for (uint32_t i = 0; i < copy.count; ++i) out[i] = list[i];
    copy.list = copy.count ? out : nullptr;
    return copy;
  }

  bool online(uint64_t generation) const { return state == State::online && generation && generation == epoch; }

 private:
  Output &output;
  enum class State : uint8_t { free, partial, online };
  State state = State::free;
  bool configured = false, video = false, started = false;
  uint64_t epoch = 0;
  Source source{};
  Head info;         // what is announced, from a connect to the withdrawal
  HeadModes modes;
  HeadMode list[pianodp::kMaxExternalTimingModes]{};

  bool stillCurrent() const { return source.current(source.context, epoch); }

  Result down(Result why)
  {
    state = State::partial;
    if (video) source.idle(source.context);
    video = false;
    if (started) output.stop();
    started = false;
    if (configured && !source.unconfigure(source.context)) return Result::held;
    configured = false;
    if (!output.release()) return Result::held;
    state = State::free;
    epoch = 0;
    source = {};
    return why;
  }
};

}  // namespace pianodpu::dp
