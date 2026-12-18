/* SPDX-License-Identifier: MIT */

// GL on Metal (AppleMetalOpenGLRenderer) begins every render pass with
// MTLStoreActionUnknown and supplies the real action afterwards through
// -setColorStoreAction:atIndex:, -setDepthStoreAction: and -setStencilStoreAction:
// (owner report 12-19, Photo Booth on Step 74: `direct-failure
// reason=command_buffer_failed op=command_buffer detail=unrepresentable Metal
// attachment state`). Before the fix the Unknown value reached the native pass,
// which only knows the four store actions 0..3, so every GL frame failed.
//   1. colour: Unknown + setColorStoreAction:Store completes
//   2. depth + colour: Unknown + setDepthStoreAction:DontCare completes
//   3. a final action that is not a real action (Unknown) is refused truthfully

namespace dm96Fixture {

id<MTLTexture> target(id<MTLDevice> device, MTLPixelFormat format, MTLStorageMode storage)
{
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:8 height:8 mipmapped:NO];
    desc.storageMode = storage;
    desc.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> texture = [device newTextureWithDescriptor:desc];
    require(texture != nil, "dm96 create the attachment texture");
    return texture;
}

MTLRenderPassDescriptor* unknownStorePass(id<MTLTexture> color, id<MTLTexture> depth)
{
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = color;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(1, 0, 0, 1);
    pass.colorAttachments[0].storeAction = MTLStoreActionUnknown;
    if (depth) {
        pass.depthAttachment.texture = depth;
        pass.depthAttachment.loadAction = MTLLoadActionClear;
        pass.depthAttachment.clearDepth = 0.5;
        pass.depthAttachment.storeAction = MTLStoreActionUnknown;
    }
    return pass;
}

} // namespace dm96Fixture

static void dm96(id<MTLDevice> device, char** argv)
{
    (void)argv;
    id<MTLCommandQueue> queue = [device newCommandQueue];
    require(queue != nil, "dm96 create the queue");

    {
        auto color = dm96Fixture::target(device, MTLPixelFormatRGBA8Unorm, MTLStorageModeShared);
        auto command = [queue commandBuffer];
        auto encoder = [command renderCommandEncoderWithDescriptor:dm96Fixture::unknownStorePass(color, nil)];
        require(encoder != nil && command.error == nil,
                command.error.localizedDescription.UTF8String ?: "dm96 begin a pass whose store action is Unknown");
        [encoder setColorStoreAction:MTLStoreActionStore atIndex:0];
        [encoder endEncoding];
        finish(command);
    }
    {
        auto color = dm96Fixture::target(device, MTLPixelFormatRGBA8Unorm, MTLStorageModeShared);
        auto depth = dm96Fixture::target(device, MTLPixelFormatDepth32Float, MTLStorageModePrivate);
        auto command = [queue commandBuffer];
        auto encoder = [command renderCommandEncoderWithDescriptor:dm96Fixture::unknownStorePass(color, depth)];
        require(encoder != nil && command.error == nil,
                command.error.localizedDescription.UTF8String ?: "dm96 begin a colour+depth pass with Unknown stores");
        [encoder setColorStoreAction:MTLStoreActionStore atIndex:0];
        [encoder setDepthStoreAction:MTLStoreActionDontCare];
        [encoder endEncoding];
        finish(command);
    }
    {
        auto color = dm96Fixture::target(device, MTLPixelFormatRGBA8Unorm, MTLStorageModeShared);
        auto command = [queue commandBuffer];
        auto encoder = [command renderCommandEncoderWithDescriptor:dm96Fixture::unknownStorePass(color, nil)];
        require(encoder != nil && command.error == nil, "dm96 begin the refusal pass");
        [encoder setColorStoreAction:MTLStoreActionUnknown atIndex:0];
        NSError* error = command.error;
        require(error && [error.localizedDescription containsString:@"setColorStoreAction"],
                "dm96 a final store action of Unknown must be refused by name");
        [encoder endEncoding];
    }
    puts("dm96 deferred GL store actions passed");
}
