// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef _IOKIT_HID_IOHIDEVENT_H
#define _IOKIT_HID_IOHIDEVENT_H

#include <IOKit/IOTypes.h>
#include <libkern/c++/OSObject.h>

typedef uint32_t IOHIDEventType;
typedef uint32_t IOHIDBiometricEventType;
typedef uint32_t IOHIDPowerType;
typedef uint32_t IOHIDPowerSubType;

enum {
    kIOHIDEventTypeTemperature = 15,
    kIOHIDEventTypePower = 25,
};

class IOHIDEvent : public OSObject {
    OSDeclareDefaultStructors(IOHIDEvent)
public:
    static IOHIDEvent *temperatureEvent(
        AbsoluteTime timeStamp,
        IOFixed temperature,
        IOOptionBits options = 0);
    static IOHIDEvent *powerEvent(
        AbsoluteTime timeStamp,
        int64_t measurement,
        IOHIDPowerType powerType,
        IOHIDPowerSubType powerSubType = 0,
        IOOptionBits options = 0);
    // For PianoPolicy's ExternalInput.cpp.
    IOHIDEventType getType();
    int32_t getIntegerValue(uint32_t field, IOOptionBits options = 0);
};

#endif /* _IOKIT_HID_IOHIDEVENT_H */
