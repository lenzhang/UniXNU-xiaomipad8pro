// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "display_follow_fixture.h"
#define OSDeclareDefaultStructors(type)
#define OSDefineMetaClassAndStructors(type, base)
struct IOUserClient {
  bool inactive = false;
  virtual ~IOUserClient() = default;
  virtual bool start(IOService *) { return true; }
  virtual void stop(IOService *) {}
  virtual IOReturn clientClose() { return kIOReturnSuccess; }
  bool isInactive() const { return inactive; }
  void terminate() { inactive = true; stop(nullptr); }
};
