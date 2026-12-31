// SPDX-License-Identifier: GPL-2.0-or-later
// Doubles for the panel-power job's wake branch of NativeGopDisplay::jobDoneAction (extracted from production by
// test_gop_wake_dpuidle.py) wired to the real PianoDpu idle decision engine (DpuIdle.h).
#pragma once

#include "DpuIdle.h"
#include "DpuModes.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

using IOReturn = int;
static constexpr IOReturn kIOReturnSuccess = 0;
#define IOLog(...) ((void)0)

struct FakeGate {
    void commandWakeup(void *, bool) {}
};
struct FakePower {};

struct NativeGopDisplay {
    pianodpu::idle::Controller idle;   // PianoDpu's controller as PianoDpuIdleDisplay drives it
    uint64_t nowMs = 0;
    bool fModeGateAttached = false;
    bool fBacklightCallout = true;
    FakeGate *fModeGate = nullptr;
    FakePower fPanelPower;
    bool fPanelHeld = false;
    std::vector<const char *> calls;

    void darkIdleLit() { calls.push_back("darkIdleLit"); }
    // PianoDpuIdleDisplay: the display change goes to the controller, and on returns once the panel runs 120 Hz again.
    bool dpuIdleDisplay(bool on)
    {
        calls.push_back(on ? "dpuIdleDisplay(true)" : "dpuIdleDisplay(false)");
        idle.display(on, nowMs);
        if (on) idle.applied(pianodpu::idle::kHighHz);
        return true;
    }
    void holdPanel() { calls.push_back("holdPanel"); }
    void queueScanoutRepair(bool) { calls.push_back("queueScanoutRepair"); }
    int restoreDynamicMode() { calls.push_back("restoreDynamicMode"); return kIOReturnSuccess; }
    bool presentationOnline() const { return true; }
    const char *logTag() const { return ""; }
    void publishDisplayPower(bool on) { calls.push_back(on ? "publishDisplayPower(true)" : "publishDisplayPower(false)"); }
    void backlightCallout(bool on) { calls.push_back(on ? "backlightCallout(true)" : "backlightCallout(false)"); }
    void swap_begin_gated() { calls.push_back("swap_begin_gated"); }
};
