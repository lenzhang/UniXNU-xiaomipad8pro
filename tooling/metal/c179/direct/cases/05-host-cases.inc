/* SPDX-License-Identifier: MIT */

static void dm05(id<MTLDevice> device, char**)
{
    auto queue = [device newCommandQueue];
    auto command = [queue commandBuffer];
    require(queue && command, "create Direct host queue and command buffer");
    finish(command);
}
