// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro, 751a0a12a6169c1af1d1d9f3e2b7ae2a8bd004cb
// SPDX-License-Identifier: BSD-2-Clause-Patent
// The panel and CLI send the same dictionary. The registry owns the effective level.
#pragma once
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>

// The SDK macro does not import into Swift.
static const uint32_t pianoTorchTerminated = kIOMessageServiceIsTerminated;

static inline io_service_t pianoTorchOpen(void)
{
  return IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoTorch"));
}

static inline int pianoTorchLevel(io_service_t s)
{
  CFTypeRef v = IORegistryEntryCreateCFProperty(s, CFSTR("piano-torch-ma"), kCFAllocatorDefault, 0);
  int ma = -1;
  if (v) {
    if (CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)v, kCFNumberIntType, &ma);
    CFRelease(v);
  }
  return ma;
}

static inline kern_return_t pianoTorchSet(io_service_t s, long long ma, long long seconds)
{
  CFMutableDictionaryRef d = CFDictionaryCreateMutable(kCFAllocatorDefault, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  if (ma < 0) {
    CFDictionarySetValue(d, CFSTR("piano-torch-set"), kCFBooleanTrue);   // the kext's default current
  } else {
    CFNumberRef n = CFNumberCreate(kCFAllocatorDefault, kCFNumberLongLongType, &ma);
    CFDictionarySetValue(d, CFSTR("piano-torch-set"), n);
    CFRelease(n);
  }
  if (seconds > 0) {
    CFNumberRef n = CFNumberCreate(kCFAllocatorDefault, kCFNumberLongLongType, &seconds);
    CFDictionarySetValue(d, CFSTR("piano-torch-seconds"), n);
    CFRelease(n);
  }
  const kern_return_t r = IORegistryEntrySetCFProperties(s, d);
  CFRelease(d);
  return r;
}
