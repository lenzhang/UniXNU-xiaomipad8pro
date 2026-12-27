// SPDX-License-Identifier: GPL-2.0-or-later
// The external display's sound, between PianoDp (the link) and PianoAudio (the DSP graph and the HAL device). PianoAudio asks the
// PianoDp service for it by name. One claim at a time, bound to one stream generation: from claim() until release() returns, the
// link keeps its clocks and its stream, whatever happened to the plug.
#pragma once
#include "../include/PianoDpDisplay.h"

namespace pianodp {

constexpr char kSoundFunction[] = "PianoDpSound";   // callPlatformFunction(name, false, const DpSoundClient *, DpSoundOps *)
constexpr char kSoundServiceClass[] = "PianoDp";

struct DpSoundOffer {
  uint64_t generation = 0;   // the stream that carries sound now, 0: none
  bool returning = false;    // with 0: a mode change stopped the same sink's stream, the next one follows
  pianodpd::Sink sink;
};

enum DpSoundRun : int { DpSoundDone = 0, DpSoundPending = 1, DpSoundRefused = -1 };

struct DpSoundOps {
  void *context = nullptr;
  // Never block. offer(): the stream a claim would take now.
  DpSoundOffer (*offer)(void *) = nullptr;
  bool (*claim)(void *, uint64_t generation) = nullptr;
  // The link's sound of the claimed stream. The link's own thread writes the registers: DpSoundPending until it did.
  DpSoundRun (*run)(void *, uint64_t generation, bool on) = nullptr;
  // Only once the DSP confirmed that the display's graph is closed. Without that confirmation the claim is kept.
  void (*release)(void *, uint64_t generation) = nullptr;
};

struct DpSoundClient {
  uint32_t size = sizeof(DpSoundClient), version = 1;
  void *context = nullptr;
  void (*changed)(void *) = nullptr;   // look at offer() again; must not block and takes no lock of the caller
};

}  // namespace pianodp
