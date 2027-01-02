// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// Stand-in for the three symbols of AppleM2ScalerCSCDriver that IOMobileGraphicsFamily refers to (UPSTREAM). Apple's driver is for a
// scaler this SoC does not have. The class of its name that WindowServer looks for is PianoA830's (board/PianoA830Mirror.cpp), and the
// kernel registers a class name only once.
#include <IOKit/IOService.h>
#include "ScalerFixedPoint.h"

// For IOAVHandler, which only Apple's display coprocessor makes: its init() fails without a scheduler, as without memory for one.
class IOAsynchronousScheduler {
public:
    static IOAsynchronousScheduler *ioAsynchronousScheduler(int (*)(void *, void *, void *, void *));
    IOReturn startThreadWithAction(int (*)(void *, void *, void *, void *), unsigned *, void *, void *, void *, void *);
};

IOAsynchronousScheduler *IOAsynchronousScheduler::ioAsynchronousScheduler(int (*)(void *, void *, void *, void *)) {return nullptr;}
IOReturn IOAsynchronousScheduler::startThreadWithAction(int (*)(void *, void *, void *, void *), unsigned *, void *, void *, void *, void *)
{
    return kIOReturnUnsupported;
}

Fx64_t Fx64_t::multiply(Fx64_t by) const {return {fx64Multiply(value, by.value)};}
