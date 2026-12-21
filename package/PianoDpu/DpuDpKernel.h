// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <IOKit/IOTypes.h>
#include "DpuDpScanout.h"

class OSObject;
class IOInterruptEventSource;

namespace pianodpu {
namespace dp {

// Callbacks are borrowed up to disconnect acknowledgement. The port
// service serializes link reconfiguration with scanout mutations.
struct Source {
  void *context;
  bool (*current)(void *, uint64_t);
  bool (*configure)(void *, uint32_t, const pianodp::DpMsaTu &);
  bool (*video)(void *);
  bool (*idle)(void *);
  bool (*unconfigure)(void *);
};

bool startDpScanout(bool fixedPanel);
void dpPanelReady();
// Checked by the cursor while holding the flip transaction lock. DP reserves the pipe before staging and through retirement.
bool dpScanoutHoldsPipe(unsigned pipe);
bool dpScanoutBlocksDirect();
// Hold the flip transaction lock for the shared MDP clock and MM0 vote.
bool dpOwnsDisplayResources();
uint64_t dpPanelMdpTarget(uint64_t panelHz);
void dpPanelMdpApplied(uint64_t panelHz);
bool dpUpdatePanelVote(uint32_t address, uint32_t value);
bool dpMmcxAtNomL1();
IOReturn dpDmaHealth(bool wait);
bool mapDpDma(unsigned slot, uint32_t bytes, void *&pixels);
bool retireDpDma(bool fetchRetired);
void cleanDpDma(const void *, size_t);
IOReturn dpScanoutRequest(void *request, const void *connection, const void *sourceOrPixels, OSObject *owner);
// Observation only: copy the staged INTF_0 words for an online generation.
bool dpScanoutIntfWords(uint64_t generation, pianodp::IntfWords &out);
IOReturn dpHeadWatch(IOInterruptEventSource *source, bool attach);

}  // namespace dp
}  // namespace pianodpu
