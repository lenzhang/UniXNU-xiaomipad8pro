// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <CoreFoundation/CoreFoundation.h>
// No IOKit headers or linkage in the paired executable. Only CF containers are real.
typedef unsigned io_service_t;
#define kIOMainPortDefault 0
#define kIOReturnNotPrivileged 1
#define kIOReturnUnsupported 2
#define kIOReturnNotReady 3
#define IOServiceMatching(s) (s)
#define IOServiceGetMatchingService(p, s) fakeOpen(s)
#define IORegistryEntrySetCFProperties fakeSet
#define IORegistryEntryCreateCFProperty fakeGet
#define IOObjectRelease(s) ((void)(s))
#ifdef __cplusplus
extern "C" {
#endif
io_service_t fakeOpen(const char *);
kern_return_t fakeSet(io_service_t, CFDictionaryRef);
CFTypeRef fakeGet(io_service_t, CFStringRef, CFAllocatorRef, int);
#ifdef __cplusplus
}
#endif
