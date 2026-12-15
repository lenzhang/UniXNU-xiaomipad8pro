/* SPDX-License-Identifier: MIT */

// The shared IOSurface import path. The buffer SPI and the plane texture
// import both route through here so the deduplication cache, the retained
// owner and the plane ownership span stay in one place. DirectMetal.inc has
// already provided the format catalog, the render backend and the state.

struct DirectPlane {
    uint64_t offset, length;
    uint32_t width, height, pitch;
};

static NAMDirectBuffer* importSurface(id<MTLDevice> device, IOSurfaceRef surface, const char*& error)
{
    if (!surface) {
        error = "missing Direct IOSurface";
        return nil;
    }
    const auto allocation = IOSurfaceGetAllocSize(surface);
    auto* address = IOSurfaceGetBaseAddress(surface);
    if (!address || !allocation) {
        error = "empty Direct IOSurface backing";
        return nil;
    }
    auto* buffer = [NAMDirectBuffer new];
    buffer.device = device;
    buffer.resourceOptions = MTLResourceStorageModeShared;
    buffer.length = allocation;
    [buffer setIosurface:surface];
    {
        std::lock_guard lock(gDirectDeviceState->surfaceMutex);
        auto key = std::tuple{IOSurfaceGetID(surface), uintptr_t(address), allocation};
        auto& cached = gDirectDeviceState->surfaceImports[key];
        buffer->backing = cached.lock();
        if (!buffer->backing) {
            // An import keeps the surface alive (CFRetain) but does not mark it in use: surface pools (WindowServer's
            // WS::SurfacePool, Core Animation's) recycle only surfaces that IOSurfaceIsInUse reports idle, so a use count
            // held for the import's lifetime made every imported surface unrecyclable and the pools allocated new ones
            // until the GPU VA window was exhausted. Command buffers mark a surface in use from commit to retire instead
            // (DirectSurfaceUses), as Apple's drivers do.
            const auto surfaceID = IOSurfaceGetID(surface);
            CFRetain(surface);
            {
                std::lock_guard refs(gDirectDeviceState->surfaceRefMutex);
                gDirectDeviceState->surfaceRefs[surfaceID].push_back(surface);
            }
            auto owner = std::shared_ptr<const void>(surface, [surfaceID](const void* ptr) {
                {
                    std::lock_guard refs(gDirectDeviceState->surfaceRefMutex);
                    auto found = gDirectDeviceState->surfaceRefs.find(surfaceID);
                    if (found != gDirectDeviceState->surfaceRefs.end()) {
                        auto& list = found->second;
                        if (auto at = std::find(list.begin(), list.end(), (IOSurfaceRef)ptr); at != list.end())
                            list.erase(at);
                        if (list.empty())
                            gDirectDeviceState->surfaceRefs.erase(found);
                    }
                }
                CFRelease(ptr);
            });
            buffer->backing = tryImportMetal(address, allocation, IOSurfaceGetID(surface), std::move(owner), error);
            if (!buffer->backing) {
                gDirectDeviceState->surfaceImports.erase(key);
                return nil;
            }
            cached = buffer->backing;
            std::erase_if(gDirectDeviceState->surfaceImports, [](const auto& entry) { return entry.second.expired(); });
        }
    }
    return buffer;
}

// The geometry and the exclusive ownership end of one surface plane. A plane
// before the surface base, a missing backing, an offset or pitch that cannot
// be expressed, or a descriptor format that is not the plane's projection all
// yield a zero span, which the caller refuses.
static DirectPlane planeSpan(IOSurfaceRef surface, NSUInteger plane, MTLPixelFormat format)
{
    DirectPlane span{};
    if (!surface || plane >= std::max(NSUInteger(1), IOSurfaceGetPlaneCount(surface)))
        return span;
    const auto planes = IOSurfaceGetPlaneCount(surface);
    const auto allocation = IOSurfaceGetAllocSize(surface);
    const auto code = IOSurfaceGetPixelFormat(surface);
    const auto address = uintptr_t(IOSurfaceGetBaseAddress(surface));
    // A non-planar surface carries its geometry in the base getters; plane 0
    // is the only plane it can name.
    const auto pitch = planes ? IOSurfaceGetBytesPerRowOfPlane(surface, plane) : IOSurfaceGetBytesPerRow(surface);
    const auto width = planes ? IOSurfaceGetWidthOfPlane(surface, plane) : IOSurfaceGetWidth(surface);
    const auto height = planes ? IOSurfaceGetHeightOfPlane(surface, plane) : IOSurfaceGetHeight(surface);
    if (!address || !pitch || pitch > UINT32_MAX || width > UINT32_MAX || height > UINT32_MAX)
        return span;
    const auto start = planes ? uintptr_t(IOSurfaceGetBaseAddressOfPlane(surface, plane)) : address;
    if (!start)
        return span;
    // Normalize a nonzero import origin once: a plane below the surface base
    // is not an offset this driver can express.
    const auto offset = start >= address ? start - address : UINT64_MAX;
    if (offset >= allocation)
        return span;
    // The descriptor's format must be the projection the surface plane
    // carries. Depth and stencil aspects have several physical
    // representations for one surface, so they stay inside their own family
    // instead of demanding one exact row.
    if (const auto projection = tex::planeProjection(code, uint32_t(plane), tex::Aspect::all)) {
        const bool depthFamily = projection->numeric == uint8_t(tex::Numeric::Depth) ||
                                 projection->numeric == uint8_t(tex::Numeric::Stencil);
        if (format > UINT32_MAX)
            return span;
        const auto requested = tex::metalKey(uint32_t(format));
        if (!requested)
            return span;
        if (depthFamily) {
            const auto* row = tex::caps(*requested);
            if (!row || !(row->aspects & (uint8_t(tex::AspectMask::depth) | uint8_t(tex::AspectMask::stencil))))
                return span;
        } else if (*requested != projection->physical) {
            return span;
        }
    }
    // Bound the ownership by the actual plane extent, the nearest following
    // plane and the allocation. The import maps whole pages, but the texture
    // may only touch bytes owned by this plane; the store padding a GMEM pass
    // needs beyond that end is staged, never claimed from a neighbor.
    uint64_t end = allocation;
    if (planes) {
        if (uint64_t(height) <= (allocation - offset) / pitch)
            end = offset + uint64_t(pitch) * height;
        for (size_t i = 0; i < planes; ++i) {
            const auto next = uintptr_t(IOSurfaceGetBaseAddressOfPlane(surface, i));
            if (next > start && next - address < end)
                end = next - address;
        }
    }
    span.offset = offset;
    span.length = end;
    span.width = uint32_t(width);
    span.height = uint32_t(height);
    span.pitch = uint32_t(pitch);
    return span;
}