// SPDX-License-Identifier: BSD-2-Clause-Patent
// An open connection expresses demand only. The two launch sessions can overlap.
// IOUserClient also routes task death through clientClose. Provider termination
// can stop a client before its connection is closed.
#pragma once
#include <IOKit/IOUserClient.h>

class PianoRotationClient : public IOUserClient {
  OSDeclareDefaultStructors(PianoRotationClient)

 public:
  static bool subscribed() { return __atomic_load_n(&readers_, __ATOMIC_ACQUIRE) != 0; }

  bool initWithTask(task_t task, void *token, UInt32 type, OSDictionary *properties) override
  {
    return IOUserClient::initWithTask(task, token, type, properties);
  }

  bool start(IOService *provider) override
  {
    if (!IOUserClient::start(provider)) return false;
    if (__atomic_add_fetch(&readers_, 1u, __ATOMIC_ACQ_REL) == 1) demandChanged();
    return true;
  }

  IOReturn clientClose() override
  {
    if (!isInactive()) terminate();
    return kIOReturnSuccess;
  }

  void stop(IOService *provider) override
  {
    if (!__atomic_sub_fetch(&readers_, 1u, __ATOMIC_ACQ_REL)) demandChanged();
    IOUserClient::stop(provider);
  }

 private:
  static uint32_t readers_;
  static void demandChanged();
};

uint32_t PianoRotationClient::readers_;
OSDefineMetaClassAndStructors(PianoRotationClient, IOUserClient)
