// SPDX-License-Identifier: BSD-2-Clause-Patent
// The clock and the display's edges of test_gop_frame_trace.py's replay. One tick is a microsecond; the panel latches at each edge.
#pragma once
constexpr uint64_t kPeriodUs = 8333, kInterruptUs = 20;   // 120 Hz; the DPU call returns this long after the edge that latched it
struct NativeGopDisplay;
extern "C" {
  // The real display holds (frame_replay_hold.cpp) and the real GPU fence with its interrupt (frame_replay_gpu.cpp).
  using ReplaySink = void (*)(uint64_t, uint32_t, uint32_t, uint32_t, uint32_t);
  using ReplayGpuSink = void (*)(uint32_t, uint32_t, uint32_t, uint32_t);
  void replayHoldStart(ReplaySink);
  uint64_t replayHoldTake();
  void replayHoldEnd(uint64_t);
  uint32_t replayHoldNewest();
  void replayGpuStart(uint32_t lastFence, ReplayGpuSink);
  void replayGpuSubmit(uint32_t fence);
  void replayGpuRetire(uint32_t fence);
}
void replayAdvance(uint64_t to);     // the clock moves on: the GPU finishes and the vsyncs come at their own times
uint32_t replayFence(const gopcompose::Job &);   // waits for the picture's fence and tells it
inline void replayLatch(uint32_t &latchUs)
{
  const uint64_t from = clockUs, edge = (clockUs / kPeriodUs + 1) * kPeriodUs;
  replayAdvance(edge + kInterruptUs);
  latchUs = uint32_t(clockUs - from);
}
