// SPDX-License-Identifier: BSD-2-Clause-Patent
// The services behind ExternalInput.h. IOHIDEventService::open with an action is IOHIDFamily's own way to hear a device's events; it
// keeps a table of clients, so the event system of macOS stays one of them (27.3: handleOpen looks the client up and adds it).
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/hid/IOHIDEvent.h>
#include <IOKit/hidevent/IOHIDEventService.h>
#include <kern/clock.h>
#include <libkern/c++/OSString.h>
#include "ExternalInput.h"

using namespace pianopolicy;

namespace {
IOService *gOwner;
ExternalGate *gGate;
void (*gMoved)(IOService *);

void event(OSObject *, OSObject *, void *, OSObject *object, IOOptionBits)
{
  if (!object || !gGate->dark()) return;
  IOHIDEvent *e = static_cast<IOHIDEvent *>(object);
  if (!externalUserInput(e->getType(), [e](uint32_t field) { return e->getIntegerValue(field); })) return;
  uint64_t ms;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ms);
  if (gGate->pass(ms / 1000000)) gMoved(gOwner);
}

// A device that goes away: our open ends with it, or its service would stay.
bool gone(void *, void *, IOService *service, IONotifier *)
{
  if (service->isOpen(gOwner)) service->close(gOwner);
  return true;
}

bool published(void *, void *, IOService *service, IONotifier *)
{
  IOHIDEventService *hid = OSDynamicCast(IOHIDEventService, service);
  OSObject *p = hid ? hid->copyProperty(kIOHIDTransportKey) : nullptr;
  const OSString *transport = OSDynamicCast(OSString, p);
  const bool external = transport && externalTransport(transport->getCStringNoCopy());
  OSSafeReleaseNULL(p);
  if (!external || !hid->open(gOwner, 0, nullptr, event)) return true;
  IOLog("PianoPolicy: external input: %s lights the display\n", hid->getName());
  return true;
}
}  // namespace

bool externalInputWatch(IOService *owner, ExternalGate *gate, void (*moved)(IOService *))
{
  gOwner = owner;
  gGate = gate;
  gMoved = moved;
  OSDictionary *match = IOService::serviceMatching("IOHIDEventService");
  if (!match) return false;
  const bool ok = IOService::addMatchingNotification(gIOTerminatedNotification, match, gone, owner, nullptr) &&
                  IOService::addMatchingNotification(gIOFirstPublishNotification, match, published, owner, nullptr);
  match->release();
  return ok;
}
