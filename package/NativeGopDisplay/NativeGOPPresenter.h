// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "GopGpuHandoff.h"
#include "GopDisplayHold.h"

class IOMemoryDescriptor;
class IOMemoryMap;
class IOInterruptEventSource;
class OSObject;

namespace gopgpu {

struct Frame {
    OSObject *surface;
    IOMemoryDescriptor *memory;
    uint64_t offset, bytes, stride;
    uint32_t width, height, format;
};

bool activate(IOMemoryMap *, const NGPMode &, IOInterruptEventSource *repair);
void deactivate(IOMemoryMap *);
Result present(IOMemoryMap *, const Frame &);
void countFallback(IOMemoryMap *, Result);
bool needsRepair(IOMemoryMap *, bool consume);

} // namespace gopgpu

// The display holds (GopDisplayHold.h) under their own lock: NGP_METHOD_HOLD's take and end (native_gop_handoff_call), the drop when the
// task's hand-off connection closes (native_gop_handoff_closed), and each display's check before it programs a queued swap
// (swap_begin_gated). A display registers an event source of its work loop; an end fires the registered sources while a swap waits
// (their action runs swap_begin_gated again). A source is unregistered before it leaves its work loop: no end fires it after that.
namespace gophold {

Verdict check(uint64_t submittedAt, uint64_t now, uint64_t guard);
Stats snapshot(unsigned *outstanding);
bool registerKick(IOInterruptEventSource *);
void unregisterKick(IOInterruptEventSource *);

} // namespace gophold
