/* SPDX-License-Identifier: MIT */
// dm-242's caller-image fixture. test-bundle-host.sh installs this dylib at a
// QuartzCore.framework path; no QuartzCore code is copied or interposed.
#import <Metal/Metal.h>

__attribute__((noinline, visibility("default")))
void dm242QuartzCoreWaitUntilScheduled(id<MTLCommandBuffer> commands)
{
    [commands waitUntilScheduled];
}
