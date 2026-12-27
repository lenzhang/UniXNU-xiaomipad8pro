// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddmr6 and contributors
// Origin: yzddmr6/onepluspad-2pro-macos@8ba1bacd308cd8c9f370867ffa0f331450a854c4 tests/metal/conformance/SharedEventPort.h
// A shared event's handle travels in an XPC message only. These take the Mach port such a message would carry out of it, and make a
// handle of a port, for a process that is given ports without XPC.
#pragma once
#import <Metal/Metal.h>

mach_port_t sharedEventPort(MTLSharedEventHandle *handle);
MTLSharedEventHandle *sharedEventHandle(mach_port_t port);
