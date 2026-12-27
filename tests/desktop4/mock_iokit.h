// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
#ifndef DESKTOP4_MOCK_IOKIT_H
#define DESKTOP4_MOCK_IOKIT_H
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/ps/IOPSKeys.h>
#include <IOKit/ps/IOPowerSources.h>
#include <IOKit/pwr_mgt/IOPMLib.h>

enum { MOCK_ASSERTIONS = 8 };
struct mock_iokit {
  const char *power;                  // "AC Power", "Battery Power", NULL: powerd does not answer
  int link;                           // PianoUsbNet: 0 absent, 1 link down, 2 link up
  char held[MOCK_ASSERTIONS][64];     // the assertions held, by type
  int registry_writes;
  io_object_t next;
};
extern struct mock_iokit gMock;
#endif
