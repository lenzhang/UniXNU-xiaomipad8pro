/* SPDX-License-Identifier: MIT */
// Data planes over Direct buffers. Tensor storage and transfers need no new
// allocation kind. Shader tensor arguments still need their own AIR ABI.
namespace direct_tensor {

static unsigned bits(MTLTensorDataType type)
{
    switch (type) {
    case MTLTensorDataTypeFloat32: case MTLTensorDataTypeInt32: case MTLTensorDataTypeUInt32: return 32;
    case MTLTensorDataTypeBFloat16: case MTLTensorDataTypeFloat16:
    case MTLTensorDataTypeInt16: case MTLTensorDataTypeUInt16: return 16;
    case MTLTensorDataTypeInt8: case MTLTensorDataTypeUInt8: return 8;
    case MTLTensorDataTypeInt4: case MTLTensorDataTypeUInt4: return 4;
    case MTLTensorDataTypeMetalFloat8UE8M0: case MTLTensorDataTypeMetalFloat8E4M3:
    case MTLTensorDataTypeMetalFloat8E5M2: return 8;
    case MTLTensorDataTypeMetalFloat4E2M1: return 4;
    case MTLTensorDataTypeInt2: case MTLTensorDataTypeUInt2: return 2;
    default: throw std::invalid_argument("unknown tensor element width");
    }
}

static size_t addProduct(size_t base, size_t n, size_t stride)
{
    size_t bytes;
    if (__builtin_mul_overflow(n, stride, &bytes) || __builtin_add_overflow(base, bytes, &bytes))
        throw std::overflow_error("tensor span overflow");
    return bytes;
}

// Byte-aligned rows, innermost first. Keep the last live byte separate
// from the packed size so that padding is neither read nor overwritten.
struct Layout {
    size_t rank = 0, width = 0, span = 0, packed = 0;
    std::array<size_t, MTL_TENSOR_MAX_RANK> count{}, pitch{};

    size_t bytes(size_t elements) const
    {
        if (width >= 8)
            return addProduct(0, elements, width / 8);
        if (elements % (8 / width))
            throw std::invalid_argument("partial byte in tensor slice");
        return elements / (8 / width);
    }

    static Layout make(MTLTensorExtents* dimensions, MTLTensorExtents* strides, unsigned width)
    {
        if (!dimensions || dimensions.rank > MTL_TENSOR_MAX_RANK || (strides && strides.rank < dimensions.rank))
            throw std::invalid_argument("missing tensor extent");
        Layout result{dimensions.rank, width};
        if (!result.rank) {
            result.span = result.packed = result.bytes(1);
            return result;
        }
        for (size_t i = 0; i < result.rank; ++i) {
            const NSInteger n = [dimensions extentAtDimensionIndex:i];
            const NSInteger stride = strides ? [strides extentAtDimensionIndex:i] : 1;
            if (n <= 0 || stride <= 0 || (!i && stride != 1))
                throw std::invalid_argument("invalid tensor extent or stride");
            result.count[i] = n;
            if (!i) {
                result.span = result.packed = result.bytes(n);
                continue;
            }
            const size_t step = strides ? result.bytes(stride) : result.span;
            if (step < result.span && n > 1)
                throw std::invalid_argument("overlapping tensor rows");
            result.pitch[i] = step;
            result.span = addProduct(result.span, n - 1, step);
            result.packed = addProduct(0, result.packed, n);
        }
        return result;
    }

    size_t rowBytes() const { return bytes(rank ? count[0] : 1); }
};

struct Slice {
    Layout layout;
    size_t offset;

    static Slice region(const Layout& full, size_t base, MTLTensorExtents* origin, MTLTensorExtents* size)
    {
        if (!origin || !size || origin.rank < full.rank || size.rank != full.rank)
            throw std::invalid_argument("incomplete tensor region");
        Layout part = Layout::make(size, nil, full.width);
        for (size_t i = 0; i < full.rank; ++i) {
            const size_t start = [origin extentAtDimensionIndex:i];
            if (start > full.count[i] || part.count[i] > full.count[i] - start)
                throw std::out_of_range("tensor slice outside data plane");
            if (!i) {
                base += full.bytes(start);
            } else {
                base += start * full.pitch[i];
                part.pitch[i] = full.pitch[i];
            }
        }
        // All products above are bounded by the checked full span.
        part.span = part.rowBytes();
        for (size_t i = 1; i < part.rank; ++i)
            part.span += (part.count[i] - 1) * part.pitch[i];
        return {part, base};
    }

    size_t address(size_t logical) const
    {
        const size_t row = layout.rowBytes();
        size_t at = offset + logical % row;
        logical /= row;
        for (size_t i = 1; i < layout.rank && logical; ++i) {
            at += logical % layout.count[i] * layout.pitch[i];
            logical /= layout.count[i];
        }
        return at;
    }
};

// Walk the two shapes in element order. A contiguous slice is one run
// even when its reshape changes rank or row length.
template<class Emit>
static void transfer(const Slice& a, const Slice& b, Emit emit)
{
    const size_t total = a.layout.packed;
    if (total != b.layout.packed)
        throw std::invalid_argument("tensor copy sizes differ");
    const size_t x = a.layout.span == total ? total : a.layout.rowBytes();
    const size_t y = b.layout.span == total ? total : b.layout.rowBytes();
    for (size_t i = 0; i < total;) {
        const size_t n = std::min(x - i % x, y - i % y);
        emit(a.address(i), b.address(i), n);
        i += n;
    }
}

} // namespace direct_tensor

@interface NAMDirectTensor : NAMDirectResource <MTLTensor> {
@public
    NAMDirectBuffer* _storage;
    direct_tensor::Layout _layout;
    MTLTensorDataType _type;
    MTLTensorExtents* _dimensions;
    MTLTensorExtents* _strides;
    MTLTensorUsage _usage;
    NAMDirectTensor* _scales;
    NSUInteger _offset;
    bool _view;
}
@end

// The auxiliary plane uses plane coordinates. Keep its own buffer, offset
// and layout so neither a blit nor a CPU slice can index it as data bytes.
@interface NAMDirectScalePlane : NAMDirectTensor <MTLTensorAuxiliaryPlane> {
@public
    MTLTensorExtents* _factors;
}
@end
@implementation NAMDirectScalePlane
- (MTLTensorExtents*)blockFactors { return _factors; }
- (MTLTensorPlaneType)planeType API_AVAILABLE(macos(27.0)) { return MTLTensorPlaneTypeScales; }
@end

static NAMDirectTensor* directTensorPlane(id<MTLTensor> tensor, MTLTensorPlaneType plane) API_AVAILABLE(macos(27.0))
{
    if (![tensor isKindOfClass:NAMDirectTensor.class])
        return nil;
    auto* t = (NAMDirectTensor*)tensor;
    if (plane == MTLTensorPlaneTypeData)
        return t;
    return plane == MTLTensorPlaneTypeScales ? t->_scales : nil;
}

@implementation NAMDirectTensor
- (id<MTLBuffer>)buffer { return _view ? _storage : nil; }
- (NSUInteger)bufferOffset { return _offset; }
- (MTLTensorExtents*)strides { return _view ? _strides : nil; }
- (MTLTensorExtents*)dimensions { return _dimensions; }
- (MTLTensorDataType)dataType { return _type; }
- (MTLTensorUsage)usage { return _usage; }
- (NSArray<id<MTLTensorAuxiliaryPlane>>*)auxiliaryPlanes API_AVAILABLE(macos(27.0))
{
    return _scales ? @[(NAMDirectScalePlane*)_scales] : @[];
}
- (MTLResourceID)gpuResourceID { return {[self argumentID]}; }
- (NSUInteger)allocatedSize { return _layout.span + _scales.allocatedSize; }
- (DirectRange)directRange { return [_storage directRange].region(_offset, _layout.span); }
- (void)transfer:(void*)bytes strides:(MTLTensorExtents*)strides origin:(MTLTensorExtents*)origin
      dimensions:(MTLTensorExtents*)dimensions upload:(bool)upload
{
    using namespace direct_tensor;
    try {
        auto* memory = static_cast<std::byte*>(_storage.contents);
        if (!memory || !bytes)
            throw std::invalid_argument("tensor data is not CPU accessible");
        const Slice device = Slice::region(_layout, _offset, origin, dimensions);
        const Slice host{Layout::make(dimensions, strides, _layout.width), 0};
        auto* data = static_cast<std::byte*>(bytes);
        const auto p = uintptr_t(data), q = uintptr_t(memory + device.offset);
        if (host.layout.span > UINTPTR_MAX - p)
            throw std::out_of_range("tensor host span overflow");
        const bool overlap = p <= q ? q - p < host.layout.span : p - q < device.layout.span;
        const Slice& src = upload ? host : device;
        const Slice& dst = upload ? device : host;
        auto* in = upload ? data : memory;
        auto* out = upload ? memory : data;
        if (overlap) {
            std::vector<std::byte> saved(src.layout.packed);
            const Slice dense{Layout::make(dimensions, nil, _layout.width), 0};
            transfer(src, dense, [&](size_t a, size_t b, size_t n) { native::copy_from_mapped(saved.data() + b, in + a, n); });
            transfer(dense, dst, [&](size_t a, size_t b, size_t n) { native::copy_to_mapped(out + b, saved.data() + a, n); });
        } else {
            transfer(src, dst, [&](size_t a, size_t b, size_t n) { native::copy_mapped(out + b, in + a, n); });
        }
    } catch (const std::exception& e) {
        piano::direct::record_failure(piano::direct::FailureReason::dispatch_validate_failed, e.what());
    }
}
- (void)replaceSliceOrigin:(MTLTensorExtents*)origin sliceDimensions:(MTLTensorExtents*)size
                 withBytes:(const void*)bytes strides:(MTLTensorExtents*)strides
{ [self transfer:const_cast<void*>(bytes) strides:strides origin:origin dimensions:size upload:true]; }
- (void)getBytes:(void*)bytes strides:(MTLTensorExtents*)strides fromSliceOrigin:(MTLTensorExtents*)origin
 sliceDimensions:(MTLTensorExtents*)size
{ [self transfer:bytes strides:strides origin:origin dimensions:size upload:false]; }
- (void)replaceSliceOrigin:(MTLTensorExtents*)origin sliceDimensions:(MTLTensorExtents*)size plane:(MTLTensorPlaneType)plane
                 withBytes:(const void*)bytes strides:(MTLTensorExtents*)strides API_AVAILABLE(macos(27.0))
{
    if (auto* target = directTensorPlane(self, plane))
        [target replaceSliceOrigin:origin sliceDimensions:size withBytes:bytes strides:strides];
    else
        [self unsupported:_cmd];
}
- (void)getBytes:(void*)bytes strides:(MTLTensorExtents*)strides fromSliceOrigin:(MTLTensorExtents*)origin
 sliceDimensions:(MTLTensorExtents*)size plane:(MTLTensorPlaneType)plane API_AVAILABLE(macos(27.0))
{
    if (auto* target = directTensorPlane(self, plane))
        [target getBytes:bytes strides:strides fromSliceOrigin:origin sliceDimensions:size];
    else
        [self unsupported:_cmd];
}
@end

static MTLSizeAndAlign directTensorSize(MTLTensorDescriptor* d)
{
    try {
        if (@available(macOS 27.0, *)) {
            if ([d.auxiliaryPlanes descriptorForPlane:MTLTensorPlaneTypeScales])
                return {}; // The size query describes a single buffer.
        }
        const auto layout = direct_tensor::Layout::make(d.dimensions, d.strides, direct_tensor::bits(d.dataType));
        const bool packed = layout.width < 8 || d.dataType == MTLTensorDataTypeMetalFloat8E4M3 ||
                            d.dataType == MTLTensorDataTypeMetalFloat8E5M2 || d.dataType == MTLTensorDataTypeMetalFloat8UE8M0;
        return {layout.span, packed ? size_t(128) : layout.width / 8};
    } catch (const std::exception&) {
        return {};
    }
}

static void directBindPlane(NAMDirectTensor* plane, id<MTLDevice> device, MTLTensorDescriptor* d,
                            MTLTensorDataType type, MTLTensorExtents* dims, MTLTensorExtents* strides,
                            id<MTLBuffer> buffer, NSUInteger offset)
{
    const auto layout = direct_tensor::Layout::make(dims, strides, direct_tensor::bits(type));
    auto storage = buffer ?: [device newBufferWithLength:layout.span options:d.resourceOptions];
    if (![storage isKindOfClass:NAMDirectBuffer.class] || storage.device != device ||
        offset > storage.length || layout.span > storage.length - offset)
        throw std::invalid_argument("tensor plane exceeds its Direct buffer");
    plane.device = device;
    plane.resourceOptions = storage.resourceOptions;
    plane.heap = storage.heap;
    plane.heapOffset = storage.heapOffset + offset;
    plane->_storage = (NAMDirectBuffer*)storage;
    plane->_view = buffer != nil;
    plane->_offset = offset;
    plane->_layout = layout;
    plane->_type = type;
    plane->_dimensions = [dims copy];
    plane->_strides = [strides copy];
    plane->_usage = d.usage;
}

static id<MTLTensor> directTensor(id<MTLDevice> device, MTLTensorDescriptor* descriptor,
                                  id<MTLBuffer> buffer, NSUInteger offset, NSError** error,
                                  MTLTensorBufferAttachments* attachments = nil)
{
    if (error)
        *error = nil;
    try {
        MTLTensorDescriptor* d = [descriptor copy];
        auto* result = [NAMDirectTensor new];
        directBindPlane(result, device, d, d.dataType, d.dimensions, d.strides, buffer, offset);
        if (@available(macOS 27.0, *)) {
            auto* aux = [d.auxiliaryPlanes descriptorForPlane:MTLTensorPlaneTypeScales];
            if (aux) {
                id<MTLBuffer> scales = [attachments bufferForPlane:MTLTensorPlaneTypeScales];
                if (buffer && !scales)
                    throw std::invalid_argument("missing tensor scale buffer");
                const auto& layout = result->_layout;
                std::array<NSInteger, MTL_TENSOR_MAX_RANK> dims{};
                for (size_t i = 0; i < layout.rank; ++i) {
                    const NSInteger factor = [aux.blockFactors extentAtDimensionIndex:i];
                    if (factor <= 0 || layout.count[i] % factor)
                        throw std::invalid_argument("tensor scale block exceeds its dimensions");
                    dims[i] = layout.count[i] / factor;
                }
                auto* shape = [[MTLTensorExtents alloc] initWithRank:layout.rank values:dims.data()];
                auto* plane = [NAMDirectScalePlane new];
                plane->_factors = [aux.blockFactors copy];
                directBindPlane(plane, device, d, aux.dataType, shape, nil, scales,
                                [attachments offsetForPlane:MTLTensorPlaneTypeScales]);
                if (layout.span > SIZE_MAX - plane->_layout.span)
                    throw std::overflow_error("tensor planes overflow");
                result->_scales = plane;
            }
        }
        return result;
    } catch (const std::exception& e) {
        if (error)
            *error = [NSError errorWithDomain:MTLTensorDomain code:MTLTensorErrorInvalidDescriptor
                                     userInfo:@{NSLocalizedDescriptionKey: @(e.what())}];
        return nil;
    }
}

@implementation NAMDirectBuffer (DirectTensor)
- (id<MTLTensor>)newTensorWithDescriptor:(MTLTensorDescriptor*)descriptor offset:(NSUInteger)offset error:(NSError**)error
{
    return directTensor(self.device, descriptor, self, offset, error);
}
@end
