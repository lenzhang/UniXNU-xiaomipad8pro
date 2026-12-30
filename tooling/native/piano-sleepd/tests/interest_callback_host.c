// SPDX-License-Identifier: BSD-2-Clause-Patent
// The installed daemon's own NativeGopDisplay and PianoDpu callbacks (piano-sleepd.c without its test hooks), called as IOKit calls
// them on a tablet: kIOMessageServicePropertyChange with the kernel's address of the property name as the argument. Reading it kills
// the daemon (pad1, 2026-12-30: SIGSEGV in strcmp at a display power change). Nothing here can sleep the Mac.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <stdio.h>
#include <stdlib.h>

static int gPower = 1;   // the fake piano-display-power

static CFTypeRef fake_property(io_registry_entry_t entry, CFStringRef key, CFAllocatorRef allocator, IOOptionBits options)
{
  (void)entry; (void)options;
  return CFEqual(key, CFSTR("piano-display-power")) ? CFNumberCreate(allocator, kCFNumberIntType, &gPower) : NULL;
}

static IOReturn no_sleep(io_connect_t connect)
{
  (void)connect;
  abort();
}

#define IORegistryEntryCreateCFProperty fake_property
#define IOPMSleepSystem no_sleep
#define main sleepd_main
#include "../piano-sleepd.c"
#undef main

#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #cond); return 1; } } while (0)

int main(void)
{
  void *const kernel_name = (void *)(uintptr_t)0xffffffe001c62789ULL;
  gQueue = dispatch_queue_create("interest-callback-host", DISPATCH_QUEUE_SERIAL);
  gAllowAC = true;   // the test Mac may be on external power
  gGopService = 1;   // names that are only compared
  gGopDisplayPower = 1;

  gPower = 0;
  gop_interest_cb(NULL, 2, kIOMessageServicePropertyChange, kernel_name);   // another service
  gop_interest_cb(NULL, 1, kIOMessageServiceIsTerminated, kernel_name);     // another message
  CHECK(gGopDisplayPower == 1 && !gTimerArmed);
  gop_interest_cb(NULL, 1, kIOMessageServicePropertyChange, kernel_name);
  CHECK(gGopDisplayPower == 0 && gDisplayOff && gTimerArmed);
  gPower = 1;
  gop_interest_cb(NULL, 1, kIOMessageServicePropertyChange, kernel_name);
  CHECK(gGopDisplayPower == 1 && !gDisplayOff && !gTimerArmed);

  gGopDisplayPower = -1;
  gGopService = IO_OBJECT_NULL;
  gDpuService = 3;
  gDpuDisplayPower = 1;
  gPower = 0;
  dpu_interest_cb(NULL, 3, kIOMessageServicePropertyChange, kernel_name);
  CHECK(gDpuDisplayPower == 0 && gDisplayOff && gTimerArmed);
  cancel_sleep_timer();
  puts("interest callbacks: ok");
  return 0;
}
