// SPDX-License-Identifier: BSD-2-Clause-Patent
#define main video4kMultiMain
#include "../../../tooling/native/video-4k-multi.mm"
#undef main
#include <cassert>

int main()
{
  std::array<Result, kMaxStreams> results;
  auto &failed = results[0];
  auto &healthy = results[1];
  failed.advance(Phase::Decode);
  const auto dropped = failed.beginFrame();
  const auto rejected = failed.beginFrame();
  const auto late = failed.beginFrame();
  // DecodeFrame's immediate error owns the rejected token. The next
  // callback still belongs to its own accepted submission.
  assert(failed.endFrame(rejected));
  failed.fail(kVTVideoDecoderMalfunctionErr);
  output(&failed, reinterpret_cast<void *>(dropped), kVTVideoDecoderMalfunctionErr,
         kVTDecodeInfo_FrameDropped, nullptr, kCMTimeInvalid, kCMTimeInvalid);
  assert(failed.pending == 1 && failed.errors == 2 && failed.firstError == kVTVideoDecoderMalfunctionErr);

  // After an error the drain only waits for already accepted callbacks.
  std::thread worker([&] { drain(nullptr, failed); });
  output(&failed, reinterpret_cast<void *>(late), kVTVideoDecoderBadDataErr,
         kVTDecodeInfo_FrameDropped, nullptr, kCMTimeInvalid, kCMTimeInvalid);
  worker.join();
  assert(!failed.pending && failed.phase == Phase::Drain && failed.errors == 3);

  // One VT call or a lost callback must never prevent the other lane from
  // reaching any of the coordinator's barriers.
  for (const auto stage : {Phase::Create, Phase::Property, Phase::Decode, Phase::Finish, Phase::Drain, Phase::Invalidate}) {
    failed.timedOut = false;
    failed.advance(stage);
    const auto target = stage < Phase::Ready ? Phase::Ready : stage < Phase::Drained ? Phase::Drained : Phase::Closed;
    const auto since = Clock::now();
    healthy.advance(target);
    assert(!allReached(results, 2, target, since + kProgressTimeout - 1ms, since));
    assert(allReached(results, 2, target, since + kProgressTimeout, since));
    assert(failed.timedOut && failed.timeoutPhase == stage && !healthy.timedOut);
  }

  // A worker can sit at the close barrier longer than the progress timeout
  // while other streams finish. Give it a fresh deadline when close starts.
  failed.timedOut = false;
  failed.advance(Phase::Drained);
  failed.progress -= 2 * kProgressTimeout;
  const auto closeBegan = Clock::now();
  assert(!allReached(results, 2, Phase::Closed, closeBegan, closeBegan));
  assert(!failed.timedOut);

  // Expiry also wakes a worker waiting for a callback that never arrives.
  failed.beginFrame();
  worker = std::thread([&] { drain(nullptr, failed); });
  const auto until = Clock::now() + 2s;
  for (;;) {
    {
      std::lock_guard guard(failed.lock);
      if (failed.phase == Phase::Drain) break;
    }
    assert(Clock::now() < until);
    std::this_thread::yield();
  }
  assert(allReached(results, 2, Phase::Drained, Clock::now() + kProgressTimeout, closeBegan));
  worker.join();
  assert(failed.timedOut && failed.pending == 1 && failed.timeoutPhase == Phase::Drain);
  std::puts("video-4k-multi host PASS: per-token error accounting, failed drain, stalled callbacks and bounded VT barriers");
}
