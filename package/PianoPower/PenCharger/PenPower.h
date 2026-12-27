// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoPower's side of the pen link (PenLink.h): what its worker calls. After the pen parts of the donor's ErhaiPower.cpp
// (PenLinkState, wakePen, the C calls, pumpPen; see UPSTREAM). All of it runs on that worker but the C calls of PenLink.h.
#pragma once
#include "PenSupply.h"

namespace pianopen {

// Once, after piano_mca_init: the link opens, the codec gets the pen's channel, a pen driver already attached looks again.
void penPowerStart(PianoMca &mca, void *workerEvent);
// The worker has a request it has not taken up: look before waiting.
bool penPowerAsked();
// runOnBus: gives fn the SC8541's bus and returns its result, or false without a bus.
void penPowerStep(PianoMca &mca, const PenSupply::Inputs &in, bool (*runOnBus)(bool (*fn)(void *ctx, pianopower::I2cBus &bus), void *ctx));
bool penPowerDirty();
uint64_t penPowerDue(bool reachable);

}  // namespace pianopen
