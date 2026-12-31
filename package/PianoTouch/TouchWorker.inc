// SPDX-License-Identifier: BSD-2-Clause-Patent
// HID integration derived from ErhaiTouch, copyright 2026 Leo Zhang and macOS-DroidVM contributors.
// Origin: lenzhang/UniXNU-xiaomipad8pro@ba3f4c833e93e47a319d8a6668f6b2baf06d4311 (native touch screen and injection).
// Adapted from Nt36536.cpp. Included by PianoTouch.cpp after the service declaration.

// Open the summary table before talking to the controller. A missing image
// or bad trim must not prevent the other TLMM clients from attaching.
void PianoTouch::run()
{
  fStartMs = nowMs();
  fChip.bus = Bus{this, busXfer, busSleep, 0, 0};
  if (!step(3, "bus: SE2 (GENI) or SPI by hand on gpio40-43")) return;
  if (!pinVa(kIrq)) {
    stage(-3, "gpio162 latch unavailable");
    return;
  }
  for (unsigned p = kMiso; p <= kCs; ++p) {
    if (!pinVa(p)) {
      stage(-3, "SPI pin unavailable");
      return;
    }
  }
  // These four pins carry SPI, never interrupts or PDC wake.
  for (unsigned p = kMiso; p <= kCs; ++p) {
    wr32(pinVa(p) + kIntrCfg, gPin[p].intrCfg & ~(pianoirq::tlmm::kCfgEnable | pianoirq::tlmm::kCfgWakeupEnable));
  }
  latchIrq();
  char why[160] = {};
  if (!fPin.open("PianoTouch", 162, pinVa(kIrq), pianoirq::tlmm::Trigger::rising, why, sizeof why, true))
    note("gpio162: %s, checking latched status every %u ms", why, kFallbackPollMs);
  __atomic_store_n(&fServing, true, __ATOMIC_RELEASE);
  for (;;) {
    const uint32_t seen = fWake.now();
    if (stopping()) return;
    syncDisplay();
    __atomic_exchange_n(&fBlankPending, false, __ATOMIC_ACQ_REL);
    if (inputQuiescing()) {
      if (stopping()) return;
      if (__atomic_load_n(&fSystemOff, __ATOMIC_ACQUIRE)) park();
      else if (fPanelPark.state() == PanelPark::requested) acknowledgePanel(seen);
      else fWake.wait(seen, kAsleepWaitMs);
      continue;
    }
    if (busUp() && step(4, "identify: engine reset, trim ID, memory map") && identify() &&
        step(5, "firmware: lcd-id, host download with the hardware CRC") && firmware() &&
        step(6, "start: payload, calibration, baseline and operating mode") && startScanning()) break;
    // A blank during initial upload aborts busXfer. Resume at bus setup on
    // the lit transition, just as for an interruption of a later reload.
    if (!inputQuiescing()) return;
  }
  if (!step(7, "frames: latched gpio162 rising edges")) return;
  setProperty("piano-touch-stage", uint64_t(uint32_t(piano_touch_stage)), 32);
  setProperty("TouchAsleep", false);
  setProperty("TouchWakeCount", uint64_t(0), 32);
  setProperty("TouchWakeReloads", uint64_t(0), 32);
  serve();
}

void PianoTouch::latchIrq()
{
  const uint32_t found = gPin[kIrq].ctl;
  setCtl(kIrq, (found & ~(kOe | (0xfu << 2) | kEgpioEnable)) | (found & kEgpioPresent ? kEgpioEnable : 0));
  fPin.latchOnly(pinVa(kIrq), pianoirq::tlmm::Trigger::rising, true);
}

void PianoTouch::acknowledgePanel(uint32_t seen)
{
  // A DMA completion can precede the end of the command on the wire.
  if (fBus == BusKind::geni && se2Clocked() && !engineIdle()) {
    fWake.wait(seen, gArgs.pollMs);
    return;
  }
  if (fPanelPark.acknowledge()) note("panel sleep: touch SPI parked");
}

bool PianoTouch::restore(const MatrixConfig &mc)
{
  const uint8_t version = fChip.fwVersion, x = fChip.xNum, y = fChip.yNum;
  // The passive reset state and version can outlive the firmware (attend1).
  // Restore SE2, then reload the retained panel image, including both CRCs.
  if (inputQuiescing()) return false;
  latchIrq();
  if (fBus == BusKind::geni) {
    if (!geniUp()) return false;
  } else pinsToGpio();
  if (fMachine.recovery.watchdog >= kWatchdogRun && fWdtState == 0xfe) {
    if (writeByte(fChip, kSwrst, 0xaa)) return false;
    IOSleep(15);  // Piano NT36532E idle software reset, touch.md §13
  }
  if (pianotouch::identify(fChip) || !firmware() || !startScanning() || inputQuiescing()) return false;
  if (piano_touch_stage != 7) stage(7, "frames restored");
  if (fMatrix->refType < 0 || version != fChip.fwVersion || x != fChip.xNum || y != fChip.yNum) matrixReset(*fMatrix, mc);
  fSequence = {};
  fStall = {};
  fLastReadMs = fLastInteraction = nowMs();
  return true;
}

void PianoTouch::quiesce()
{
  fPin.mask();
  fStorm.reset();
  fDoze.cancel();
  fIdleDoze = {};
  const uint64_t now = nowMs();
  lost(now);
  penGone();
  burst(now, false, true);
}

bool PianoTouch::liveContact() const
{
  return trackerLive(fTracker) || !nativeIdle(fNative) || !fTrackpad.idle();
}

// The latch has already been masked and cleared. Even a duplicate probe
// requires a new edge. No GPIO level or expired backoff can start a read.
uint32_t PianoTouch::readAnnounced()
{
  const uint64_t now = nowMs();
  ++fEdges;
  ++fEdgesSinceStats;
  fQuiet.edge(now);
  const bool idle = fBus == BusKind::geni && !liveContact() && !fPen.near() && !fMachine.recovery.watchdog;
  if (idle) fStorm.expire(now);
  else fStorm.reset();
  if (idle && fStorm.probeNext() && peekFrame(fChip, fSequence) == FramePeek::duplicate) {
    ++fStale;
    __atomic_add_fetch(&fDuplicatePeeks, 1u, __ATOMIC_RELAXED);
    fStorm.observed(FrameResult::duplicate, now);
  } else {
    if (fStorm.drainNext()) __atomic_add_fetch(&fStormDrains, 1u, __ATOMIC_RELAXED);
    ++fReads;
    ++fReadsSinceStats;
    const uint64_t since = now - fLastReadMs;
    fLastReadMs = now;
    const EngineWait wait0 = gWait;
    const uint64_t t0 = nowUs(), cpu0 = cpuNs();
    const int rc = readFrame(fChip, fFrame, kMaxFrame);
    const uint32_t us = uint32_t(nowUs() - t0);
    const uint64_t cpu1 = cpuNs(), waited = gWait.ns - wait0.ns;
    fReadUsSum += us;
    if (us > fReadUsMax) fReadUsMax = us;
    // A blank may land between the DMA doorbell and completion. Discard
    // the whole packet before feeding either the matrix or the pen stream.
    if (inputQuiescing()) return 0;
    if (rc) ++fReadErrors;
    const FrameResult result = rc ? FrameResult::invalid : frame(us);
    if (!rc) {
      __atomic_add_fetch(&fCost.frames, 1u, __ATOMIC_RELAXED);
      __atomic_add_fetch(&fCost.readUs, us, __ATOMIC_RELAXED);
      __atomic_add_fetch(&fCost.waitNs, waited, __ATOMIC_RELAXED);
      __atomic_add_fetch(&fCost.copyNs, cpu1 - cpu0 - waited, __ATOMIC_RELAXED);
      __atomic_add_fetch(&fCost.decodeNs, cpuNs() - cpu1, __ATOMIC_RELAXED);
      __atomic_add_fetch(&fCost.sleeps, gWait.sleeps - wait0.sleeps, __ATOMIC_RELAXED);
      __atomic_add_fetch(&fCost.late, gWait.late - wait0.late, __ATOMIC_RELAXED);
      __atomic_add_fetch(&fCost.polls, gWait.polls - wait0.polls, __ATOMIC_RELAXED);
    }
    fMachine.recovery.observed(result);
    if (fMachine.recovery.pending) {
      quiesce();
      return 0;
    }
    if (idle) fStorm.observed(result, now);
    if (result == FrameResult::usable && (liveContact() || fMatrix->pointCount || fPen.near() || since >= StaleIrq::kDozeIdleMs))
      fLastInteraction = now;
    if (interruptsContact(result) && liveContact()) lost(nowMs());   // a watchdog block; the tracker holds through dropped frames
  }
  const uint32_t pause = fStorm.backoffMs();
  if (pause) {
    __atomic_add_fetch(pause == 16 ? &fBackoff16 : &fBackoff32, 1u, __ATOMIC_RELAXED);
    if (gArgs.mode == kIdleOpMode && !fDoze.pending() && fStorm.reDozeDue(now, fLastInteraction) &&
        !inputQuiescing() && !liveContact()) {
      fStorm.reDozed = true;
      __atomic_add_fetch(&fReDozes, 1u, __ATOMIC_RELAXED);
      fDozeFor = IdleDoze::Send::none;
      if (sendHostCommand(fChip, kCmdOpMode, kIdleOpMode) == kOk) fDoze.sent(nowMs());
      else __atomic_add_fetch(&fReDozeErrors, 1u, __ATOMIC_RELAXED);
    }
  }
  return pause;
}

// The idle mode asked for again after a touch (TouchPace.h IdleDoze). Nothing is sent, and no answer is read, while anything is on the
// glass or a frame waits to be read, so a finger that lands meanwhile finds the bus free; one that lands between the two commands
// keeps the controller active.
void PianoTouch::idleDozeStep(uint64_t now, uint32_t &wait)
{
  const bool clear = gArgs.mode == kIdleOpMode && fMatrix->haveReference && !fMatrix->pointCount && !liveContact() && !fPen.near() &&
                     fStorm.run < StaleIrq::kBackoffAt && !fMachine.recovery.watchdog && !fMachine.recovery.pending;
  if (fDoze.pending() && (fDozeFor == IdleDoze::Send::none || clear)) return;   // one command at a time
  if (!clear && fDozeFor != IdleDoze::Send::none) fDoze.cancel();
  if (clear && fPin.latched()) return;
  const IdleDoze::Send send = fIdleDoze.step(now, clear, fQuiet.quiet, fLastInteraction, gArgs.baseline != 0);
  if (send != IdleDoze::Send::none) {
    const bool mode = send == IdleDoze::Send::mode;
    if (mode) __atomic_add_fetch(&fIdleAsks, 1u, __ATOMIC_RELAXED);
    fDozeFor = send;
    if (sendHostCommand(fChip, mode ? kCmdOpMode : kCmdIdleBaseline, mode ? kIdleOpMode : kIdleBaselineUpdate) == kOk) fDoze.sent(nowMs());
    else __atomic_add_fetch(&fIdleErrors, 1u, __ATOMIC_RELAXED);
  }
  if (fIdleDoze.modeMs) wakeBy(wait, now, fIdleDoze.modeMs);
}

uint32_t PianoTouch::serviceStep(const MatrixConfig &mc, bool &armed)
{
  syncDisplay();
  const bool blank = __atomic_exchange_n(&fBlankPending, false, __ATOMIC_ACQ_REL);
  const bool systemOff = __atomic_load_n(&fSystemOff, __ATOMIC_ACQUIRE);
  const bool held = fPanelPark.state() != PanelPark::released;
  const bool coverClosed = fHallFollow.dark();
  const int display = displayState();
  fPower.step(systemOff, display, held || blank || coverClosed);
  flushReleases();
  if (fScreenLock && __atomic_load_n(&fAxesWant, __ATOMIC_RELAXED) >= 0) {
    IOLockLock(fScreenLock);
    nativeSwitch();
    IOLockUnlock(fScreenLock);
  }
  // The controller has one command register, and what fDoze waits for may still be in it: the pen's scan (synchronous, setPenScan)
  // waits for that answer, 110 ms at most. A download comes after quiesce(), which drops it.
  const bool commandOut = fDoze.pending();
  if (fMachine.phase == WakePhase::Active && !inputQuiescing() && !commandOut) penStep();

  struct Ops {
    PianoTouch &t;
    const MatrixConfig &mc;
    bool &armed;
    uint64_t timeMs() const { return nowMs(); }
    bool quiescing() const { return t.inputQuiescing(); }
    void onSleep() { t.quiesce(); }
    bool irqLive() const { return t.fPin.live(); }
    bool irqLatched() const { return t.fPin.latched(); }
    void maskAndClearIrq() { t.fPin.mask(); t.fPin.clear(); }
    void armIrq() { t.fPin.arm(); armed = true; }
    uint32_t readAnnounced() { return t.readAnnounced(); }
    bool reloadFirmware() {
      const bool ok = t.restore(mc);
      t.setProperty("TouchRecoveryFailed", !ok);
      note("recovery: SRAM restoration %s", ok ? "complete" : "interrupted or failed");
      return ok;
    }
  } ops{*this, mc, armed};
  const WakePhase before = fMachine.phase;
  const uint32_t reloads = fMachine.reloads;
  uint32_t wait = fMachine.step(ops, !fPower.reporting());
  if (before != fMachine.phase || reloads != fMachine.reloads) {
    setProperty("TouchAsleep", fMachine.phase == WakePhase::Asleep);
    setProperty("TouchWakeCount", uint64_t(fMachine.wakes), 32);
    setProperty("TouchWakeReloads", uint64_t(fMachine.reloads), 32);
  }
  // An entire off/on pair can arrive during DMA. Consume the off first,
  // then process the current lit state without sleeping on the old event.
  if (blank && display != pianodisplay::kOff && !coverClosed && !held && !systemOff) return 0;
  if ((fNativeDelivery.retry || fMtDelivery.retry) && wait > 1000) wait = 1000;  // waitParked release retry
  if (fMachine.phase != WakePhase::Active || inputQuiescing()) return wait;

  const uint64_t pass = nowMs();
  fQuiet.step(pass);
  idleDozeStep(pass, wait);
  if (fDoze.due(pass) && (fDozeFor == IdleDoze::Send::none || !fPin.latched())) {
    uint8_t status = 0xff;
    const bool ok = read(fChip, fChip.eventBuf + kEvHostCmd, &status, 1) == kOk;
    const StormDoze::Ack ack = fDoze.observed(pass, ok, status);
    const bool storm = fDozeFor == IdleDoze::Send::none;
    if (ack == StormDoze::Ack::done && fDozeFor != IdleDoze::Send::baseline)
      __atomic_add_fetch(storm ? &fReDozeAcks : &fIdleAcks, 1u, __ATOMIC_RELAXED);
    if (ack == StormDoze::Ack::failed) __atomic_add_fetch(storm ? &fReDozeErrors : &fIdleErrors, 1u, __ATOMIC_RELAXED);
  }
  if (fDoze.pending()) wakeBy(wait, pass, fDoze.pollMs);
  else if (commandOut) wait = 0;   // a pen's scan may be due
  penPass(pass);
  if (fQuiet.quiet && !fMatrix->haveReference) matrixSettle(*fMatrix);
  const StallAction stall = fStall.action(liveContact(), pass);
  if (stall == StallAction::lift) {
    trackerLift(fTracker);
    contacts(fStall.lastDecodedMs);
    touches(fStall.lastDecodedMs);
  }
  if (stall != StallAction::none && liveContact()) lost(pass);
  if (liveContact()) wakeBy(wait, pass, fStall.lastDecodedMs + kStallMs);
  if (!fQuiet.quiet) wakeBy(wait, pass, fQuiet.lastEdgeMs + kQuietMs);
  burst(pass, !fStorm.backoffMs() && (!fQuiet.quiet || liveContact() || fPen.near()));
  if (fBurst.held) wakeBy(wait, pass, fBurst.lastBusyMs + kHoldMs);
  return wait;
}

void PianoTouch::serve()
{
  MatrixConfig mc;
  mc.threshold = int32_t(gArgs.threshold);
  const Calibration *cal = kUnitCalibrationPresent && calibrationValid(kUnitCalibration) ? &kUnitCalibration : nullptr;
  mc.cal = cal;
  const Orientation o = chooseOrientation(fPanel, cal, gArgs.flip, kUnitInvertYOverride);
  mc.flipX = o.flipX;
  mc.flipY = o.flipY;
  fPenPanel = {o.flipX, o.flipY};
  if (o.mismatch)
    note("WARNING: lcd-id gpio100 says %s but the calibration's project_vendor_id %d is %s: orientation follows the calibration, "
         "the firmware image gpio100", panelName(fPanel), cal->projectVendorId, panelName(o.calibrationPanel));
  note("orientation: flip X %u, Y %u (%s; panel %s by %s), position %s", o.flipX, o.flipY, o.why, panelName(o.panel),
       o.calibrationPanel != kPanelUnknown ? "the calibration" : fPanel != kPanelUnknown ? "gpio100" : "default",
       cal ? "from the unit's electrode maps and edge mapping" : "linear over the matrix");
  matrixReset(*fMatrix, mc);
  trackerReset(fTracker, trackConfig());
  fLastInteraction = fLastReadMs = fLastStatsMs = nowMs();
  pianoirq::WakeStats wakes = pianoirq::wakeStats(pianoirq::wakeLogMs());
  while (!stopping()) {
    // Both generations precede the drain. Pin::wait checks them again
    // after registering the wait, closing the arm/block race.
    const uint32_t control = fWake.now(), edge = fPin.gen();
    takeNumbers(mc);
    bool armed = false;
    const uint32_t wait = serviceStep(mc, armed);
    const uint64_t now = nowMs();
    pianoirq::WakeStats::Window w;
    if (wakes.due(now, &w))
      note("idle: %u wakeups in %u s, irq %u, latched %u, wakes %u, reloads %u, failed %u",
           w.wakeups, w.seconds, w.irqs, fMachine.drainedFrames, fMachine.wakes,
           fMachine.reloads, fMachine.reloadFailures);
    if (now - fLastStatsMs >= (now - fStartMs < 30000 ? 5000 : 60000)) stats(now);
    if (stopping()) break;
    if (fPanelPark.state() == PanelPark::requested && !armed && !fPower.reporting()) {
      acknowledgePanel(control);
    } else if (__atomic_load_n(&fSystemOff, __ATOMIC_ACQUIRE) && fPower.mode == PowerMode::suspended) {
      park();
    } else if (__atomic_load_n(&fInjectPending, __ATOMIC_ACQUIRE)) {
      playInject(mc);
    } else if (wait) {
      if (armed) {
        const bool woke = fPin.wait(edge, wait, fWake, control);
        wakes.count(fPin.gen() != edge ? pianoirq::Woke::irq : woke ? pianoirq::Woke::kick : pianoirq::Woke::timeout);
      } else {
        wakes.count(fWake.wait(control, wait, false) ? pianoirq::Woke::kick : pianoirq::Woke::timeout);
      }
    }
    if (armed) fPin.mask();
  }
  quiesce();
}
