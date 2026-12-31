// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4
// Nt36536.cpp PEN_IN_USE and Sm8750Dpu.cpp steady dispatch, adapted to
// PianoDpu.cpp. An open connection is the demand. No user timing words.
#pragma once
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSMetaClass.h>

bool dpuPenHold(bool &held, bool on);  // DpuSlices.cpp

class PianoPenRateClient : public IOUserClient {
  OSDeclareDefaultStructors(PianoPenRateClient)
  bool held = false;

 public:
  bool start(IOService *provider) override
  {
    return IOUserClient::start(provider) && dpuPenHold(held, true);
  }

  IOReturn clientClose() override
  {
    dpuPenHold(held, false);
    if (!isInactive()) terminate();
    return kIOReturnSuccess;
  }

  void stop(IOService *provider) override
  {
    dpuPenHold(held, false);
    IOUserClient::stop(provider);
  }
};

OSDefineMetaClassAndStructors(PianoPenRateClient, IOUserClient)

IOReturn PianoDpu::newUserClient(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **out)
{
  if (type != 0x70656e72)  // 'penr', piano-panel-rate.c
    return IOService::newUserClient(task, security, type, properties, out);
  *out = nullptr;
  if (IOUserClient::clientHasPrivilege(task, kIOClientPrivilegeAdministrator) != kIOReturnSuccess &&
      IOUserClient::clientHasPrivilege(task, kIOClientPrivilegeConsoleUser) != kIOReturnSuccess)
    return kIOReturnNotPrivileged;
  auto *client = OSTypeAlloc(PianoPenRateClient);
  if (!client) return kIOReturnNoMemory;
  if (!client->initWithTask(task, security, type, properties) || !client->attach(this)) {
    client->release();
    return kIOReturnError;
  }
  if (!client->start(this)) {
    client->detach(this);
    client->release();
    return kIOReturnNotReady;
  }
  *out = client;
  return kIOReturnSuccess;
}
