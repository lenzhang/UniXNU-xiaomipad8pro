// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "GopGpuHandoff.h"
#include "GopDisplayHold.h"

class IOMemoryDescriptor;
class IOMemoryMap;
class IOInterruptEventSource;
class IOWorkLoop;
class OSObject;

namespace gopgpu {

struct Product {
    OSObject *(*lookup)(uint32_t);
    OSObject *surface = nullptr;
    NGPImage layout = {};
};
struct Frame {
    OSObject *surface;
    IOMemoryDescriptor *memory;
    uint64_t offset, bytes, stride;
    uint32_t width, height, format;
    Product *product = nullptr;  // valid only during this offer
};

bool activate(IOMemoryMap *, const NGPMode &, IOInterruptEventSource *repair);
void deactivate(IOMemoryMap *);
Result present(IOMemoryMap *, const Frame &);
void countFallback(IOMemoryMap *, Result);
bool needsRepair(IOMemoryMap *, bool consume);

} // namespace gopgpu

// The display holds (GopDisplayHold.h) under their own lock: NGP_METHOD_HOLD's take and end (native_gop_handoff_call), the drop when the
// task's hand-off connection closes (native_gop_handoff_closed), and each display's check before it programs a queued swap
// (swap_begin_gated). An end wakes waiting queues. A failure visits both queues under each display's work loop before its
// interval can be reclaimed.
namespace gophold {

struct DisplayQueue {
    using Drop = void (*)(OSObject *, const Failure &);
    DisplayQueue *next = nullptr;
    uint64_t serial = 0;
    IOWorkLoop *loop = nullptr;
    OSObject *owner = nullptr;
    IOInterruptEventSource *kick = nullptr;
    Drop drop = nullptr;
};

Verdict check(uint64_t submittedAt, Time now, uint64_t guard, uint32_t swapID = 0);
uint32_t newest();   // the frame timeline's: the newest hold a swap submitted now waits for (0: none)
Stats snapshot(unsigned *outstanding, Incident (*recent)[kRecentHolds] = nullptr);
void registerQueue(DisplayQueue &, IOWorkLoop *, OSObject *, IOInterruptEventSource *, DisplayQueue::Drop);
void unregisterQueue(DisplayQueue &);

} // namespace gophold
