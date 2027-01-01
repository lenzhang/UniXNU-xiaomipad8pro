// SPDX-License-Identifier: GPL-2.0-or-later
// Included by cursor_hold_fixture.h with the real queue, admission and
// completion methods. The simulated worker cannot choose a completion ID.
static Job takeBatch(NativeGopDisplay &d)
{
  Job work{};
  assert(!d.state.draining && takeJob(d.fSlot, d.fBusy, &work));
  d.state.accounting.work.begin();
  return work;
}

static void finishBatch(NativeGopDisplay &d, uint64_t stamp, bool latched = true)
{
  assert(d.fBusy.serial);
  finishJob(d.fBusy, &d.fDoneSerial, d.fWaitSerial);
  d.state.flight.finish(d.fDoneSerial, {latched, stamp, stamp, 0});
  d.state.accounting.work.finish(latched);
}

static void joined()
{
  Scene s;
  auto &d = s.d;
  IOSurface third{3200, 2136};
  IOSurface *desktop[] = {&s.nextBase, &third, &s.scanout};
  uint32_t id = UINT32_MAX - 2;
  const auto next = [&] { if (!++id) ++id; return id; };
  for (unsigned frame = 0; frame < 720; ++frame) {
    now = {1000 + 8333ull * frame, 1000 + 8333ull * frame};
    auto base = s.base(next());
    base.surface[0] = desktop[frame % 3];
    auto first = s.move(next(), 1400);
    auto last = s.move(next(), frame & 1 ? 1597 : 1610);
    d.submit(base, false);
    d.submit(first, true);
    d.submit(last, true);
    const auto wakes = d.lock.wakes;
    d.drainSwaps_gated(0);
    assert(!d.queue && !d.current && d.state.flight.count == 3 && d.lock.wakes == wakes + 1);
    const auto job = takeBatch(d);
    assert(job.kind == Job::kFull && job.base == base.surface[0] && job.overlay == &s.glyph);
    assert(job.x1 == last.destination[3].x && job.fenced);
    assert(!d.completeInFlight());
    d.state.noteVblank(frame + 1, now.absolute);
    for (auto target : {last.id, first.id, base.id}) {
      using namespace gopswap;
      for (unsigned flags : {0u, 1u, 2u, 8u, 9u, 0x40u}) {
        assert(d.state.evaluate(target, flags | kSwapWaitNonBlocking, 0, 0, true).verdict == WaitVerdict::NonBlockingBusy);
        assert(d.state.evaluate(target, flags, 5, 0, true, true).verdict == WaitVerdict::TimedOut);
      }
    }
    finishBatch(d, now.absolute + 8333);
    assert(d.completeInFlight() && !d.fPipe.pending && !d.state.outstandingCount);
    assert(d.completed[frame * 3] == last.id && d.completed[frame * 3 + 1] == first.id && d.completed.back() == base.id);
  }
  assert(d.completed.size() == 2160 && d.dropped.empty());
}

static void heldAndLate()
{
  Scene s;
  auto &d = s.d;
  now = {1000, 1000};
  const auto hold = s.take();
  auto base = s.base(10), move = s.move(11);
  d.submit(base, false);
  d.submit(move, true);
  assert(d.drainSwaps_gated(0).waitingForHold && d.queue == &base);
  assert(takeBatch(d).onlyCursorPosition());
  ++d.state.flight.readers;
  ++d.state.flight.readers;
  finishBatch(d, 100);
  s.end(hold);
  d.drainSwaps_gated(0);
  const auto job = takeBatch(d);
  assert(job.kind == Job::kFull && job.fence == d.producerFence);
  finishBatch(d, 200);
  assert(!d.completeInFlight());
  --d.state.flight.readers;
  assert(!d.completeInFlight() && d.completed.empty());
  --d.state.flight.readers;
  assert(d.completeInFlight() && d.completed == std::vector<uint32_t>({11, 10}));
  assert(d.stamps == std::vector<uint64_t>({100, 200}));

  auto late = s.move(12, 250);
  d.submit(late, true);
  d.drainSwaps_gated(0);
  takeBatch(d);
  assert(!d.completeInFlight() && d.state.isOutstanding(12));
  finishBatch(d, 0, false);
  assert(d.completeInFlight() && d.dropped == std::vector<uint32_t>{12} && d.completed.size() == 2);

  IOMFBSwapIORequest batch[17];
  for (unsigned i = 0; i < 17; ++i) {
    batch[i] = s.move(20 + i, 1510 + i);
    d.submit(batch[i], true);
  }
  d.drainSwaps_gated(0);
  assert(d.state.flight.full() && d.queue == &batch[0]);
  takeBatch(d);
  finishBatch(d, 300);
  assert(d.completeInFlight() && d.completed.size() == 18);
  d.drainSwaps_gated(0);
  assert(!d.queue && d.state.flight.empty() && d.completed.size() == 19);

  auto stop = s.base(40);
  d.submit(stop, false);
  d.drainSwaps_gated(0);
  d.discardInFlight();
  assert(d.state.flight.empty() && d.dropped.back() == 40);
}

static void orderedCases()
{
  for (unsigned test = 0; test < 11; ++test) {
    Scene s;
    IOSurface otherGlyph{64, 64};
    now = {1000, 1000};
    const auto hold = s.take();
    auto swap = s.move(1);
    switch (test) {
    case 0: swap.surface[3] = &otherGlyph; break;
    case 1: ++s.glyph.seed; break;
    case 2: s.d.fModeActive = true; break;
    case 3: s.d.fPowerPublishedOn = false; break;
    case 4:
      s.d.fExternal = true;
      s.d.fFlipMode = false;
      s.d.fMaxLayers = 1;
      s.d.fPipe.layers.surface[1] = s.d.fPipe.layers.surface[3] = nullptr;
      swap = s.base(1);
      break;
    case 5: swap.destination[3].x = -8; break;
    case 6: swap.surface[3] = nullptr; break;
    case 7:
      s.d.fSlot.busy = s.d.fPipe.forcedRefreshJob(&s.d.fSlot.job);
      assert(s.d.fSlot.busy);
      break;
    case 8: s.glyph.extents = {{0, 0, 24, 24}}; break;
    case 9: swap.destination[3].w = 83; break;
    case 10: swap.source[3] = {1, 2, 60, 60}; break;
    }
    now = {2000, 2000};
    s.d.submit(swap, test != 4);
    assert(s.d.drainSwaps_gated(0).waitingForHold && s.d.state.flight.empty() && !s.d.state.hold.cursorBypasses);
    // Continuous time advanced in sleep while the awake-time guard did not.
    if (test == 3)
      now = {5002000, 2100};
    if (test == 2 || test == 3) {
      s.d.state.cursorHoldImage = {};
      s.d.fModeActive = false;
      s.d.fPowerPublishedOn = true;
      assert(s.d.drainSwaps_gated(0).waitingForHold);
    }
    s.end(hold);
    assert(!s.d.drainSwaps_gated(0).waitingForHold);
    auto work = takeBatch(s.d);
    assert(work.fenced && !work.cursorPositionOnly && work.fence == s.d.producerFence);
    if (test == 9) assert(work.cursor.width == 83);
    if (test == 10) assert(work.cursor.source == swap.source[3]);
    assert(!s.d.state.hold.cursorBypasses && s.d.state.hold.deferredSwaps == 1);
    finishBatch(s.d, 300);
    assert(s.d.completeInFlight());
  }
}

static void movesDuringAcquire()
{
  Scene s;
  auto &d = s.d;
  d.fPanel.flipped = true;
  auto base = s.base(1);
  now = {1000, 1000};
  d.submit(base, false);
  d.drainSwaps_gated(0);
  d.state.current = takeBatch(d);
  const auto serial = d.fBusy.serial;
  d.fTimedVblankStamp = now.absolute;
  uint64_t deadline = 0;
  for (unsigned id = 2; id <= 34; ++id) {
    auto move = s.move(id, 1200 + id);
    d.submit(move, true);
    d.drainSwaps_gated(0);
    d.latch = false;
    d.showWaitingCursor();
    assert(!d.completeInFlight() && d.fSlot.busy && !d.fCapture.active);
    d.latch = true;
    d.state.flight.readers = 1;
    d.cursorWaitSlice(deadline);
    now = {deadline, deadline};
    d.cursorWaitSlice(deadline);
    assert(!d.completeInFlight() && d.state.current.x1 == move.destination[3].x && !d.fSlot.busy);
    d.state.flight.readers = 0;
    assert(d.completeInFlight() && d.completed.back() == id && d.stamps.back() == now.absolute);
    assert(d.state.flight.count == 1 && d.state.isOutstanding(1) && d.fBusy.serial == serial);
    d.showWaitingCursor();
    assert(d.presented == id - 1);
  }
  // The slot also has a newer frame. Only its independently ready glyph passes.
  IOSurface replacement{64, 64};
  auto next = s.base(35), change = s.move(36);
  change.surface[3] = &replacement;
  d.submit(next, false);
  d.submit(change, true);
  d.drainSwaps_gated(0);
  d.showWaitingCursor();
  assert(!d.completeInFlight() && d.fBusy.overlay == &s.glyph);
  d.readyGlyph = true;
  d.showWaitingCursor();
  assert(d.completeInFlight() && d.completed.back() == 36 && d.fBusy.overlay == &replacement);
  assert(d.fSlot.busy && !d.fSlot.job.overlayChanged && d.fSlot.job.base == next.surface[0]);
  finishBatch(d, 400000);
  assert(d.completeInFlight() && d.completed.back() == 1);
  d.state.current = takeBatch(d);
  auto hide = s.move(37);
  hide.surface[3] = nullptr;
  d.submit(hide, true);
  d.drainSwaps_gated(0);
  auto again = s.move(38);
  d.submit(again, true);
  d.drainSwaps_gated(0);
  d.showWaitingCursor();
  assert(!d.completeInFlight() && d.fSlot.job.ordered && d.presented == 34);
  finishBatch(d, 500000);
  assert(d.completeInFlight() && d.completed.back() == 35);
  takeBatch(d);
  finishBatch(d, 510000);
  assert(d.completeInFlight() && d.completed.back() == 38 && d.state.flight.empty());
}

// The bands of a frame read its glyph while the pointer goes on. All of it is one write for a shot.
static void movesDuringComposition()
{
  Scene s;
  auto &d = s.d;
  auto &pointer = d.state.composeCursor;
  d.fPanel.flipped = true;
  d.fDirectNeedsShadow = true;
  auto base = s.base(1);
  now = {1000, 1000};
  d.submit(base, false);
  d.drainSwaps_gated(0);
  d.state.current = takeBatch(d);
  d.fTimedVblankStamp = now.absolute;
  d.fRelbufInfoLatch = 77;
  d.fCapture.beginWrite();   // the copy thread's, around the job: the fixture stops a second one inside
  pointer.begin(true);
  assert(!pointer.active);   // the switch
  pointer.enabled = true;
  pointer.begin(true);
  for (unsigned id = 2; id <= 40; ++id) {
    auto move = s.move(id, 1200 + int(id) * 40);
    d.submit(move, true);
    d.drainSwaps_gated(0);
    if (!pointer.at) d.cursorWaitSlice(pointer.at);
    assert(pointer.at > now.absolute && !pointer.due(now.absolute));
    now = {pointer.at, pointer.at};
    assert(pointer.due(now.absolute));
    d.cursorWaitSlice(pointer.at);
    assert(d.completeInFlight() && d.completed.back() == id && d.state.current.x1 == move.destination[3].x);
    assert(d.fCapture.active && d.fRelbufInfoLatch == 77 && d.state.current.overlay == &s.glyph && pointer.moves == id - 1);
    assert(d.state.isOutstanding(1));
  }
  // Another picture would let go of the glyph the bands read. It waits, ready or not, and the frame's own job keeps it.
  IOSurface replacement{64, 64};
  auto change = s.move(41);
  change.surface[3] = &replacement;
  d.submit(change, true);
  d.drainSwaps_gated(0);
  d.readyGlyph = true;
  const auto presented = d.presented;
  d.showWaitingCursor();
  assert(d.presented == presented && !d.completeInFlight() && d.fSlot.busy && d.state.current.overlay == &s.glyph && !d.state.moving.overlay);
  // The rows are done.
  pointer.active = false;
  d.fCapture.finishWrite();
  d.showWaitingCursor();
  assert(d.presented == presented + 1 && d.completeInFlight() && d.completed.back() == 41 && d.state.current.overlay == &replacement);
  assert(!d.fCapture.active && pointer.moves == 39);
  finishBatch(d, 900000);
  assert(d.completeInFlight() && d.completed.back() == 1 && d.state.flight.empty());
}

// A miss leaves the place as it was. A pause, a stop or a drain takes nothing.
static void refusedDuringComposition()
{
  for (unsigned test = 0; test < 4; ++test) {
    Scene s;
    auto &d = s.d;
    auto &pointer = d.state.composeCursor;
    d.fPanel.flipped = true;
    auto base = s.base(1), move = s.move(2, 1300);
    now = {1000, 1000};
    d.submit(base, false);
    d.drainSwaps_gated(0);
    d.state.current = takeBatch(d);
    d.submit(move, true);
    d.drainSwaps_gated(0);
    const int x = d.state.current.x1;
    pointer.enabled = true;
    pointer.begin(true);
    d.fRelbufInfoLatch = 77;
    d.fCapture.beginWrite();
    if (test == 0) d.latch = false;
    if (test == 1) d.fDirectBarrier = true;
    if (test == 2) d.fCopyStop = true;
    if (test == 3) d.state.draining = true;
    d.showWaitingCursor();
    assert(!d.completeInFlight() && d.fSlot.busy && d.state.current.x1 == x && !pointer.moves && !d.presented);
    assert(d.fCapture.active && d.fRelbufInfoLatch == 77 && !d.lock.held);
  }
  // Looks end at the limit, and for good once there is no plane to move.
  ComposeCursor p;
  p.enabled = true;
  p.begin(true);
  assert(p.due(0));
  p.at = 10;
  p.looked(true, 5, 8);
  assert(p.active && !p.due(9) && p.due(10));
  p.looked(true, 4, 8);
  assert(p.at == ComposeCursor::kNever && !p.due(UINT64_MAX - 1));
  p.begin(true);
  p.looked(false, 0, 8);
  assert(p.at == ComposeCursor::kNever);
  p.begin(false);
  assert(!p.due(1));
}

int main()
{
  movesDuringAcquire();
  movesDuringComposition();
  refusedDuringComposition();
  joined();
  heldAndLate();
  orderedCases();
  std::puts("N41: 34 early pointer latches, 720 joined triple-buffer frames, wrap, priority, two readers, miss, full ring, shutdown, eleven hold cases, 39 moves during a composition");
}
