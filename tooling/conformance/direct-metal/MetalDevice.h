// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddmr6 and contributors
// Origin: yzddmr6/onepluspad-2pro-macos@8ba1bacd308cd8c9f370867ffa0f331450a854c4 userland/bench/metal/MetalDevice.h
#pragma once
#import <Metal/Metal.h>

// Installed Metal device. The conformance harness owns candidate redirection.
id<MTLDevice> openMetalDevice();
