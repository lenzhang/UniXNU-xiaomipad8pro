/* SPDX-License-Identifier: MIT */
// Included in NAMDirectDeviceMethods so the runtime installs these selectors.
- (MTLSizeAndAlign)tensorSizeAndAlignWithDescriptor:(MTLTensorDescriptor*)descriptor API_AVAILABLE(macos(26.0))
{
    return directTensorSize(descriptor);
}
- (id<MTLTensor>)newTensorWithDescriptor:(MTLTensorDescriptor*)descriptor error:(NSError**)error API_AVAILABLE(macos(26.0))
{
    return directTensor(self, descriptor, nil, 0, error);
}
- (id<MTLTensor>)newTensorWithDescriptor:(MTLTensorDescriptor*)descriptor
                             attachments:(MTLTensorBufferAttachments*)attachments error:(NSError**)error API_AVAILABLE(macos(27.0))
{
    id<MTLBuffer> storage = [attachments bufferForPlane:MTLTensorPlaneTypeData];
    if (!storage) {
        if (error)
            *error = [NSError errorWithDomain:MTLTensorDomain code:MTLTensorErrorInvalidDescriptor
                                     userInfo:@{NSLocalizedDescriptionKey: @"missing tensor data plane"}];
        return nil;
    }
    return directTensor(self, descriptor, storage, [attachments offsetForPlane:MTLTensorPlaneTypeData], error, attachments);
}
