/* SPDX-License-Identifier: MIT */

// The shared IOSurface import path. The buffer SPI and the plane texture
// import both route through here so the deduplication cache, the retained
// owner and the plane ownership span stay in one place. DirectMetal.inc has
// already provided the format catalog, the render backend and the state.

extern "C" uint32_t IOSurfaceGetCompressionTypeOfPlane(IOSurfaceRef surface, size_t plane);

// Where the display reads this surface's pixels: SurfacePixels.h answers the same there, from the same numbers.
static SurfacePixels directSurfacePixels(IOSurfaceRef surface)
{
    if (!surface || IOSurfaceGetPlaneCount(surface) != 1)
        return {};
    return surfacePixels({IOSurfaceGetPixelFormat(surface), 1, IOSurfaceGetCompressionTypeOfPlane(surface, 0),
        uintptr_t(IOSurfaceGetBaseAddressOfPlane(surface, 0)) - uintptr_t(IOSurfaceGetBaseAddress(surface)),
        IOSurfaceGetWidthOfPlane(surface, 0), IOSurfaceGetHeightOfPlane(surface, 0),
        IOSurfaceGetBytesPerElementOfPlane(surface, 0), IOSurfaceGetAllocSize(surface)}, directDesktopTiles());
}

// The desktop's tiles in the surface itself. The image must be the layout the DPU was promised, to the byte.
static tex::TextureLayout directSurfaceTiles(const tex::TextureSpec& imported, const SurfacePixels& pixels)
{
    auto spec = imported;
    spec.linear_import.reset();
    spec.mode = tex::LayoutMode::ubwc;
    auto image = tex::TextureLayout::create(spec);
    const auto& m = image.mips().front();
    if (m.flag_offset != pixels.flagsOffset || m.flag_pitch != pixels.flagsBytesPerRow || m.flag_slice_bytes != pixels.flagsBytes ||
        m.offset != pixels.offset || m.row_pitch != pixels.bytesPerRow || m.slice_bytes != pixels.bytes)
        throw std::invalid_argument("Direct UBWC layout differs from the display's");
    return image;
}

struct DirectPlane {
    uint64_t offset, length;
    uint32_t width, height, pitch;
    // Raw IOSurface geometry read before validation so diagnostics never
    // report synthetic zeros when a format or bounds check rejects a plane.
    uint64_t rawOffset;
    size_t rawWidth, rawHeight, rawPitch;
    const char* error;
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
        auto& state = *gDirectDeviceState;
        std::lock_guard lock(state.surfaceMutex);
        auto key = std::tuple{IOSurfaceGetID(surface), uintptr_t(address), allocation};
        auto& imports = state.surfaceImports;
        const auto [entry, inserted] = imports.try_emplace(key);
        if (inserted)
            state.surfaceImportCount.store(imports.size(), std::memory_order_relaxed);
        auto& cached = entry->second;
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
                imports.erase(entry);
                state.surfaceImportCount.store(imports.size(), std::memory_order_relaxed);
                return nil;
            }
            // A surface this plugin draws as UBWC5 tiles: the display's guard (SurfacePixels.h) accepts it over
            // a pre-UBWC plugin's rows in the same lossless-tagged surface.
            if (directSurfacePixels(surface).compressed())
                IOSurfaceSetValue(surface, CFSTR(SurfaceUbwcValueKeyLiteral), kCFBooleanTrue);
            cached = buffer->backing;
            std::erase_if(imports, [](const auto& item) { return item.second.expired(); });
            state.surfaceImportCount.store(imports.size(), std::memory_order_relaxed);
        }
    }
    return buffer;
}

// Derive a packed row pitch when an IOSurface leaves bytesPerRow absent (0)
// while carrying a real backing and extent. Never claims past remainingBytes.
static uint32_t deriveDirectSurfacePitch(size_t rawPitch, size_t width, size_t height,
                                         uint64_t remainingBytes, const tex::FormatCaps* row) noexcept
{
    if (rawPitch)
        return rawPitch <= UINT32_MAX ? uint32_t(rawPitch) : 0;
    if (!row || !width || !height || !remainingBytes || width > UINT32_MAX || height > UINT32_MAX)
        return 0;
    const uint64_t bw = std::max<uint64_t>(1, row->bw);
    const uint64_t bh = std::max<uint64_t>(1, row->bh);
    const uint64_t xBlocks = (uint64_t(width) + bw - 1) / bw;
    const uint64_t yBlocks = (uint64_t(height) + bh - 1) / bh;
    if (!xBlocks || !yBlocks || !row->bytes || xBlocks > UINT32_MAX / row->bytes)
        return 0;
    const uint64_t packed = xBlocks * row->bytes;
    if (packed > UINT32_MAX || packed > remainingBytes / yBlocks)
        return 0;
    return uint32_t(packed);
}

// A packed-video plane seen through a wider colour element: the view's
// bytes-per-element is an integer multiple of the plane's and its width is at
// most the plane width scaled by that ratio (960 pairs of 2 bytes as 480
// elements of 4, or 1920 luma bytes as 480 elements of 4). The caller has
// already refused a view that is not colour; the pitch, height and allocation
// bounds in planeSpan apply to this view unchanged.
static bool scaledPlaneView(const tex::FormatCaps& requested, const tex::FormatCaps& planeCaps,
                            size_t planeWidth, NSUInteger width) noexcept
{
    if (!planeCaps.bytes || requested.bytes % planeCaps.bytes)
        return false;
    return planeWidth <= UINT32_MAX && width <= planeWidth / (requested.bytes / planeCaps.bytes);
}

// The geometry and the exclusive ownership end of one surface plane. A plane
// before the surface base, a missing backing, an offset or pitch that cannot
// be expressed, or a descriptor format whose physical storage is incompatible
// with the plane all yield a zero-length span with span.error set, while
// preserving the raw IOSurface geometry for diagnostics.
static DirectPlane planeSpan(IOSurfaceRef surface, NSUInteger plane, MTLTextureDescriptor* desc)
{
    DirectPlane span{};
    if (!surface || plane >= std::max(NSUInteger(1), IOSurfaceGetPlaneCount(surface))) {
        span.error = "Direct IOSurface plane does not exist";
        return span;
    }
    const auto planes = IOSurfaceGetPlaneCount(surface);
    const auto allocation = IOSurfaceGetAllocSize(surface);
    const auto code = IOSurfaceGetPixelFormat(surface);
    const auto address = uintptr_t(IOSurfaceGetBaseAddress(surface));
    // A non-planar surface carries its geometry in the base getters; plane 0
    // is the only plane it can name.
    const auto rawPitch = planes ? IOSurfaceGetBytesPerRowOfPlane(surface, plane) : IOSurfaceGetBytesPerRow(surface);
    const auto rawWidth = planes ? IOSurfaceGetWidthOfPlane(surface, plane) : IOSurfaceGetWidth(surface);
    const auto rawHeight = planes ? IOSurfaceGetHeightOfPlane(surface, plane) : IOSurfaceGetHeight(surface);
    const auto start = planes ? uintptr_t(IOSurfaceGetBaseAddressOfPlane(surface, plane)) : address;
    const auto rawOffset = (address && start && start >= address) ? uint64_t(start - address) : 0;
    span.rawPitch = rawPitch;
    span.rawWidth = rawWidth;
    span.rawHeight = rawHeight;
    span.rawOffset = rawOffset;

    if (!address || !allocation || !start) {
        span.error = "empty Direct IOSurface backing";
        return span;
    }
    // Normalize a nonzero import origin once: a plane below the surface base
    // is not an offset this driver can express.
    const auto offset = start >= address ? uint64_t(start - address) : UINT64_MAX;
    if (offset >= allocation) {
        span.error = "Direct IOSurface plane offset exceeds its allocation";
        return span;
    }
    const MTLPixelFormat format = desc ? desc.pixelFormat : MTLPixelFormatInvalid;
    const auto requested = format <= UINT32_MAX ? tex::metalKey(uint32_t(format)) : std::nullopt;
    const auto* requestedCaps = requested ? tex::caps(*requested) : nullptr;
    // Validate physical storage compatibility against the surface plane's
    // projection (matching Apple's _mtlValidateStrideTextureParameters).
    // Uncompressed colour and biplanar YCbCr planes allow width-scaled colour
    // reinterpretations. A packed-video view whose element is wider than the
    // plane's must contain a whole number of plane elements and stay inside
    // the scaled plane width; pitch, height and allocation bounds still apply.
    if (const auto projection = tex::planeProjection(code, uint32_t(plane), tex::Aspect::all)) {
        const bool depthFamily = projection->numeric == uint8_t(tex::Numeric::Depth) ||
                                 projection->numeric == uint8_t(tex::Numeric::Stencil);
        if (!requested || !requestedCaps) {
            span.error = "unsupported Direct texture pixel format";
            return span;
        }
        const auto& planeCaps = tex::requireCaps(projection->physical);
        const bool packedVideo = tex::plane_encoding(code, 0).valid_bits != 0;
        if (depthFamily) {
            if (!(requestedCaps->aspects & (uint8_t(tex::AspectMask::depth) | uint8_t(tex::AspectMask::stencil)))) {
                span.error = "Direct IOSurface format is incompatible with plane";
                return span;
            }
        } else if (requestedCaps->aspects != uint8_t(tex::AspectMask::color) ||
                   ((requestedCaps->bw > 1 || requestedCaps->bh > 1) &&
                    planeCaps.bw == 1 && planeCaps.bh == 1) ||
                   (packedVideo && requestedCaps->copyClass != planeCaps.copyClass &&
                    !scaledPlaneView(*requestedCaps, planeCaps, rawWidth, desc ? desc.width : 0))) {
            span.error = "Direct IOSurface format is incompatible with plane";
            return span;
        }
    }
    if (const auto pixels = directSurfacePixels(surface); pixels.compressed()) {
        // The pixels are compressed as BGRA8 blocks of the whole frame: no other format or extent can address them.
        if (requested != tex::Format::bgra8_unorm && requested != tex::Format::bgra8_srgb) {
            span.error = "Direct IOSurface format is incompatible with plane";
            return span;
        }
        if (desc.width != rawWidth || desc.height != rawHeight || desc.textureType != MTLTextureType2D ||
            desc.mipmapLevelCount != 1 || desc.sampleCount != 1) {
            span.error = "Direct texture is not the whole compressed IOSurface";
            return span;
        }
        span.length = pixels.offset + pixels.bytes;
        span.width = uint32_t(rawWidth);
        span.height = uint32_t(rawHeight);
        span.pitch = uint32_t(pixels.bytesPerRow);
        return span;
    }
    // Single-plane allocSize-only IOSurfaces carry width=height=bpr=0; use the
    // requested descriptor extent in that case while strictly bounding against
    // the real IOSurface allocation. Any surface with nonzero width/height keeps
    // its reported plane extent.
    const bool allocOnly = !planes && !rawPitch && !rawWidth && !rawHeight;
    const size_t width = allocOnly && desc ? desc.width : rawWidth;
    const size_t height = allocOnly && desc ? desc.height : rawHeight;
    if (!width || !height || width > UINT32_MAX || height > UINT32_MAX) {
        span.error = "Direct IOSurface plane has invalid dimensions";
        return span;
    }
    const uint64_t remaining = allocation - offset;
    const auto planeProjection = !allocOnly ? tex::planeProjection(code, uint32_t(plane), tex::Aspect::all) : std::nullopt;
    const auto* pitchCaps = planeProjection ? &tex::requireCaps(planeProjection->physical) : requestedCaps;
    const uint32_t pitch = deriveDirectSurfacePitch(rawPitch, width, height, remaining, pitchCaps);
    if (!pitch) {
        span.error = "Direct IOSurface texture exceeds its plane";
        return span;
    }
    const uint64_t bh = requestedCaps ? std::max<uint64_t>(1, requestedCaps->bh) : 1;
    const uint64_t yBlocks = (uint64_t(height) + bh - 1) / bh;
    if (!rawPitch && yBlocks > remaining / pitch) {
        span.error = "Direct IOSurface texture exceeds its plane";
        return span;
    }
    // Bound the ownership by the actual plane extent, the nearest following
    // plane and the allocation. The import maps whole pages, but the texture
    // may only touch bytes owned by this plane; the store padding a GMEM pass
    // needs beyond that end is staged, never claimed from a neighbor.
    uint64_t end = allocation;
    if (planes) {
        if (yBlocks <= remaining / pitch)
            end = offset + uint64_t(pitch) * yBlocks;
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
    span.pitch = pitch;
    return span;
}
