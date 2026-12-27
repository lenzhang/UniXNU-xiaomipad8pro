// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddmr6 and contributors
// Origin: yzddmr6/onepluspad-2pro-macos@8ba1bacd308cd8c9f370867ffa0f331450a854c4 userland/bench/metal/MetalDevice.mm
#import "MetalDevice.h"

id<MTLDevice> openMetalDevice() {
    return MTLCreateSystemDefaultDevice() ?: MTLCopyAllDevices().firstObject;
}
