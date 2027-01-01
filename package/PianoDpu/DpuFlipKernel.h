// SPDX-License-Identifier: GPL-2.0-or-later
// PianoDpu B1b in the kernel (DpuFlip.cpp).
#pragma once
#include <IOKit/IOLocks.h>
#include <IOKit/IOReturn.h>
#include "DpuSurvey.h"

class IOService;
class OSSymbol;
namespace pianodp { struct IntfWords; }
struct PianoDpuScanoutRequest;
struct PianoDpuScanoutDiagnostics;

namespace pianodpu {

namespace flip { struct Stats; struct CleanQualification; struct CursorSnapshot; }
namespace scaler { struct Snapshot; }
namespace external { struct Timing; }

// piano-dpu=2: B1b flip startup (docs/drivers/dpu.md section 8) on the calling thread, after the survey s and m
// (smmuLevel: piano-dpu-smmu, 3 lets a bank the boot loader translates be walked and taken over). On success, the thread watches the surface on the panel (piano-dpu-watch) and logs the summaries.
void flipRun(IOService *owner, const Survey &s, const SmmuSurvey &m, uint32_t smmuLevel, bool reserveDp, uint32_t measuredFramePeriodUs);

// PianoDpu::callPlatformFunction: true when name is "PianoDpuFlip" (PianoDpuFlipClient.h), with *result set.
bool flipFunction(const OSSymbol *name, void *request, void *handoff, void *cursor, void *fenceObservedUs, IOReturn *result);
IOReturn scaleRecoveryFunction(void *op, void *source);
// K11 #6: the vsync clients (PianoDpuVblank; p2 the IOInterruptEventSource on arm), with *result set.
bool vblankFunction(void *request, void *source, void *timestamp, IOReturn *result);
bool flipStatsSnapshot(flip::Stats &stats, flip::CleanQualification &clean, flip::CursorSnapshot *cursor = nullptr);
bool flipScalerSnapshot(scaler::Snapshot &);
IOReturn scanoutRead(PianoDpuScanoutRequest *request, PianoDpuScanoutDiagnostics *diagnostics);
// The slices' Io::waitEdge (DpuSlices.h waitFrameEdge, DpuModeSwitch.h waitPosition): one wait of the vsync wake with
// the enable on for it. Caller holds flipTransactionLock(). False: no live line — the caller keeps its spin.
bool flipVsyncWait(uint32_t us);

// Continuous AVR, internal panel only. Hold and resume under flipTransactionLock().
bool flipStillHold();
void flipStillResume(unsigned hz);
bool prepareStillTiming(unsigned ctl, unsigned hz);
void flipActivity();
void flipInput();                 // an input report: the selected rate for two seconds (DpuStill.h)
IOReturn steadyFunction(bool on);
bool flipStillActive();
bool flipStillAllowed();
bool flipStillSwitch(bool on);  // live; with the panel paused its wake takes it. false: quarantined, or a long frame did not end
void flipStillStats(uint32_t (&words)[6]);   // enters, exits, at once, lost, last and longest wait in us

// The MM0 bandwidth vote with the fullscreen video's fetch added (DpuSlices.cpp; the flip engine's Config::videoVote).
bool voteVideoBandwidth(uint32_t hz, uint32_t videoKBps);

// Serializes timing and PCC transactions with flips.
IOLock *flipTransactionLock();
void flipInvalidateCleanEpochs();   // caller holds flipTransactionLock()
void flipRouteChanged();   // after a store that may have changed what the cursor plane's route check reads; any thread, no lock
void flipSetFramePeriodUs(uint32_t us);   // caller holds flipTransactionLock(); 0 = 120 Hz (the latch timeout as configured)
bool flipDirectBusy();             // caller holds flipTransactionLock()
bool flipClearCursor();            // caller holds flipTransactionLock()
bool flipPresentationQuarantined();
void flipQuarantinePresentation();  // caller holds flipTransactionLock()
void flipHoldPresentation();        // caller holds flipTransactionLock(); no flips until flipPanelEnd(false), as under a sleeping panel
uint32_t flipPendingUnderruns(bool clear);   // underruns acknowledged by the interrupt handler

// The panel worker calls these as a pair after the flip ladder has finished.
bool flipPanelBegin(bool requireShadow = false);
void flipPanelEnd(bool paused);
bool flipPanelPaused();  // Caller holds the flip transaction lock.

// The DisplayPort output (DpuExternal.h), for the DP service's head. Start: black at the timing, frames of that generation taken from
// then on; the pixel clock runs and the shared clock and bandwidth are voted. Stop: false when the timing engine did not stop at a
// frame's end; the output is down and its windows are gone either way. None of them takes the panel's flip lock.
bool externalReady();
bool externalStart(uint64_t generation, const external::Timing &timing);
bool externalStop();
uint32_t externalFrames();
void externalIntfWords(pianodp::IntfWords &);

uint64_t flipIrqGated();  // display interrupts taken with the display clocks off: nothing read or acknowledged

}  // namespace pianodpu
