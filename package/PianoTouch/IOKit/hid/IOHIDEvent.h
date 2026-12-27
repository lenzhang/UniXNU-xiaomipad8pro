// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/yzddmr6/onepluspad-2pro-macos commit 8ba1bacd308cd8c9f370867ffa0f331450a854c4,
// drivers/common/hid/IOKit/hid/IOHIDEvent.h, with only the event the pen posts.
// IOHIDEventService.h includes this name and macOS's SDK does not carry it. IOHIDFamily exports the function.
#ifndef _IOKIT_HID_IOHIDEVENT_H
#define _IOKIT_HID_IOHIDEVENT_H

#include <IOKit/IOTypes.h>
#include <libkern/c++/OSObject.h>

typedef uint32_t IOHIDEventType;
typedef uint32_t IOHIDBiometricEventType;

class IOHIDEvent : public OSObject {
  OSDeclareDefaultStructors(IOHIDEvent)
public:
  static IOHIDEvent *vendorDefinedEvent(AbsoluteTime timeStamp, UInt32 usagePage, UInt32 usage, UInt32 version, UInt8 *data,
                                        UInt32 length, IOOptionBits options = 0);
};

#endif
