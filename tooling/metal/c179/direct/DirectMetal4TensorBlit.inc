/* SPDX-License-Identifier: MIT */
// Use the same byte-granular blits as a pitched texture transfer. In
// particular a short last row must never copy the next tensor's bytes.
namespace direct_tensor {

static void blit(NAMDirectBlitEncoder* encoder, NAMDirectBuffer* source, const Slice& a,
                 NAMDirectBuffer* destination, const Slice& b)
{
    auto record = [&](size_t src, size_t dst, uint32_t bytes, uint32_t rows, uint32_t sp, uint32_t dp) {
        const auto read = [source viewAt:src length:bytes + size_t(rows - 1) * sp];
        const auto write = [destination viewAt:dst length:bytes + size_t(rows - 1) * dp];
        [encoder recordBlit:render::Blit{read, write, bytes, rows, sp, dp, 0, true}
                     source:source destination:destination];
    };
    // Padded matrices need one pitched blit, not an operation per row.
    if (a.layout.rank == 2 && b.layout.rank == 2 && a.layout.count == b.layout.count &&
        a.layout.rowBytes() <= UINT32_MAX && a.layout.count[1] <= UINT32_MAX &&
        a.layout.pitch[1] <= UINT32_MAX && b.layout.pitch[1] <= UINT32_MAX) {
        record(a.offset, b.offset, uint32_t(a.layout.rowBytes()), uint32_t(a.layout.count[1]),
               uint32_t(a.layout.pitch[1]), uint32_t(b.layout.pitch[1]));
        return;
    }
    transfer(a, b, [&](size_t src, size_t dst, size_t n) {
        while (n) {
            const uint32_t bytes = uint32_t(std::min<size_t>(n, UINT32_MAX & ~3u));
            record(src, dst, bytes, 1, 0, 0);
            src += bytes;
            dst += bytes;
            n -= bytes;
        }
    });
}

} // namespace direct_tensor

@implementation NAMDirectBlitEncoder (DirectTensor)
- (void)copyFromTensor:(id<MTLTensor>)source sourceOrigin:(MTLTensorExtents*)from sourceDimensions:(MTLTensorExtents*)size
              toTensor:(id<MTLTensor>)destination destinationOrigin:(MTLTensorExtents*)to
 destinationDimensions:(MTLTensorExtents*)extent
{
    using namespace direct_tensor;
    try {
        if (self.ended || ![source isKindOfClass:NAMDirectTensor.class] || ![destination isKindOfClass:NAMDirectTensor.class] ||
            source.device != self.device || destination.device != self.device || source.dataType != destination.dataType)
            throw std::invalid_argument("incompatible Direct tensor copy");
        auto* src = (NAMDirectTensor*)source;
        auto* dst = (NAMDirectTensor*)destination;
        const auto a = Slice::region(src->_layout, src->_offset, from, size);
        const auto b = Slice::region(dst->_layout, dst->_offset, to, extent);
        if (a.layout.packed != b.layout.packed)
            throw std::invalid_argument("tensor reshape changes the element count");
        const auto read = [src->_storage directRange].region(a.offset, a.layout.span);
        const auto write = [dst->_storage directRange].region(b.offset, b.layout.span);
        if (read.overlaps(write)) {
            // Snapshot on the command timeline. An earlier dispatch may
            // produce the input, and a later row can alias an earlier output.
            const Slice dense{Layout::make(size, nil, a.layout.width), 0};
            auto* scratch = (NAMDirectBuffer*)[self.device newBufferWithLength:a.layout.packed options:MTLResourceStorageModePrivate];
            if (!scratch)
                throw std::runtime_error("tensor copy staging allocation failed");
            blit(self, src->_storage, a, scratch, dense);
            blit(self, scratch, dense, dst->_storage, b);
        } else {
            blit(self, src->_storage, a, dst->_storage, b);
        }
    } catch (const std::exception& e) {
        [self fail:@(e.what())];
    }
}
- (void)copyFromTensor:(id<MTLTensor>)source sourceOrigin:(MTLTensorExtents*)from sourceDimensions:(MTLTensorExtents*)size
           sourcePlane:(MTLTensorPlaneType)sourcePlane toTensor:(id<MTLTensor>)destination destinationOrigin:(MTLTensorExtents*)to
 destinationDimensions:(MTLTensorExtents*)extent destinationPlane:(MTLTensorPlaneType)plane API_AVAILABLE(macos(27.0))
{
    auto* src = directTensorPlane(source, sourcePlane);
    auto* dst = directTensorPlane(destination, plane);
    if (!src || !dst)
        [self fail:@"tensor copy requires a bound plane"];
    else
        [self copyFromTensor:src sourceOrigin:from sourceDimensions:size toTensor:dst destinationOrigin:to
       destinationDimensions:extent];
}
@end
