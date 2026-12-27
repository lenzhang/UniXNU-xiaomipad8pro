// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <IOKit/IOTypes.h>
#include "DpuDpSession.h"
#include "../PianoDp/DpObserve.h"

class OSObject;
class IOInterruptEventSource;

namespace pianodpu {
namespace dp {

bool startDpScanout(bool fixedPanel);
// The MDP core clock and the MM0 vote serve both outputs. Held across one change of either; taken inside any other lock of the driver.
class DisplayResources {
 public:
  DisplayResources();
  ~DisplayResources();
  DisplayResources(const DisplayResources &) = delete;
};
// With DisplayResources held.
bool dpOwnsDisplayResources();
uint64_t dpPanelMdpTarget(uint64_t panelHz);
void dpPanelMdpApplied(uint64_t panelHz);
bool dpUpdatePanelVote(uint32_t address, uint32_t value);
bool dpMmcxAtNomL1();
IOReturn dpScanoutRequest(void *request, const void *connection, const void *source, OSObject *owner);
// Observation only: the INTF_0 words of an online generation.
bool dpScanoutIntfWords(uint64_t generation, pianodp::IntfWords &out);
IOReturn dpHeadWatch(IOInterruptEventSource *source, bool attach);

}  // namespace dp
}  // namespace pianodpu
