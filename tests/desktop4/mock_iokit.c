// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The IOKit calls of piano-keepawake and piano-power-settings, answered from memory. The tests link this file instead of the framework, so
// no assertion, registry or power-source call of theirs can reach this Mac.
#include "mock_iokit.h"
#include <stdio.h>
#include <string.h>

enum { INTERFACE = 101, CONTROLLER = 102, ITERATOR = 103 };
const mach_port_t kIOMainPortDefault = 0;
struct mock_iokit gMock;

CFTypeRef IOPSCopyPowerSourcesInfo(void) { return gMock.power ? CFRetain(kCFBooleanTrue) : NULL; }
CFStringRef IOPSGetProvidingPowerSourceType(CFTypeRef blob)
{
  (void)blob;
  return !strcmp(gMock.power, "AC Power") ? CFSTR("AC Power") : CFSTR("Battery Power");
}
static void nothing(void *info) { (void)info; }
CFRunLoopSourceRef IOPSNotificationCreateRunLoopSource(IOPowerSourceCallbackType callback, void *context)
{
  (void)callback;
  (void)context;
  CFRunLoopSourceContext c = {.perform = nothing};
  return CFRunLoopSourceCreate(kCFAllocatorDefault, 0, &c);
}

IOReturn IOPMAssertionCreateWithName(CFStringRef type, IOPMAssertionLevel level, CFStringRef name, IOPMAssertionID *id)
{
  (void)level;
  (void)name;
  for (unsigned i = 0; i < MOCK_ASSERTIONS; ++i)
    if (!gMock.held[i][0]) {
      CFStringGetCString(type, gMock.held[i], sizeof gMock.held[i], kCFStringEncodingUTF8);
      *id = i + 1;
      return kIOReturnSuccess;
    }
  return kIOReturnNoResources;
}
IOReturn IOPMAssertionRelease(IOPMAssertionID id)
{
  if (!id || id > MOCK_ASSERTIONS || !gMock.held[id - 1][0]) return kIOReturnNotFound;
  gMock.held[id - 1][0] = 0;
  return kIOReturnSuccess;
}

CFMutableDictionaryRef IOServiceMatching(const char *name)
{
  (void)name;
  return NULL;
}
kern_return_t IOServiceGetMatchingServices(mach_port_t port, CFDictionaryRef matching, io_iterator_t *it)
{
  (void)port;
  (void)matching;
  gMock.next = gMock.link ? INTERFACE : IO_OBJECT_NULL;
  *it = ITERATOR;
  return KERN_SUCCESS;
}
io_object_t IOIteratorNext(io_iterator_t it)
{
  (void)it;
  const io_object_t o = gMock.next;
  gMock.next = IO_OBJECT_NULL;
  return o;
}
kern_return_t IORegistryEntryGetParentEntry(io_registry_entry_t entry, const io_name_t plane, io_registry_entry_t *parent)
{
  (void)entry;
  (void)plane;
  *parent = CONTROLLER;
  return KERN_SUCCESS;
}
boolean_t IOObjectConformsTo(io_object_t object, const io_name_t name) { return object == CONTROLLER && !strcmp(name, "PianoUsbNet"); }
kern_return_t IOObjectRelease(io_object_t object)
{
  (void)object;
  return KERN_SUCCESS;
}
CFTypeRef IORegistryEntryCreateCFProperty(io_registry_entry_t entry, CFStringRef key, CFAllocatorRef allocator, IOOptionBits options)
{
  (void)options;
  if (entry == INTERFACE && CFEqual(key, CFSTR("BSD Name"))) return CFStringCreateCopy(allocator, CFSTR("en9"));
  const int up = 3;
  if (entry == CONTROLLER && CFEqual(key, CFSTR("IOLinkStatus"))) return gMock.link > 1 ? CFNumberCreate(allocator, kCFNumberIntType, &up) : NULL;
  return NULL;
}
kern_return_t IORegistryEntrySetCFProperties(io_registry_entry_t entry, CFTypeRef properties)
{
  (void)entry;
  (void)properties;
  ++gMock.registry_writes;
  return KERN_SUCCESS;
}

// piano-power-settings only: the tests keep its driver states in files, so no service is ever found.
io_registry_entry_t IORegistryEntryFromPath(mach_port_t port, const io_string_t path)
{
  (void)port;
  (void)path;
  return 0;
}
io_service_t IOServiceGetMatchingService(mach_port_t port, CFDictionaryRef matching)
{
  (void)port;
  (void)matching;
  return IO_OBJECT_NULL;
}
IONotificationPortRef IONotificationPortCreate(mach_port_t port)
{
  (void)port;
  return NULL;
}
void IONotificationPortSetDispatchQueue(IONotificationPortRef notify, dispatch_queue_t queue)
{
  (void)notify;
  (void)queue;
}
kern_return_t IOServiceAddMatchingNotification(IONotificationPortRef notify, const io_name_t type, CFDictionaryRef matching,
                                               IOServiceMatchingCallback callback, void *refcon, io_iterator_t *it)
{
  (void)notify, (void)type, (void)matching, (void)callback, (void)refcon;
  *it = IO_OBJECT_NULL;
  return KERN_FAILURE;
}
kern_return_t IOServiceAddInterestNotification(IONotificationPortRef notify, io_service_t service, const io_name_t type,
                                               IOServiceInterestCallback callback, void *refcon, io_object_t *notification)
{
  (void)notify, (void)service, (void)type, (void)callback, (void)refcon;
  *notification = IO_OBJECT_NULL;
  return KERN_FAILURE;
}
