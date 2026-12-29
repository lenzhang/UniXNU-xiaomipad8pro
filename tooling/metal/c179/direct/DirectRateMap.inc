/* SPDX-License-Identifier: MIT AND BSD-2-Clause-Patent */

// Rasterization rate maps. Metal lets a GPU round the quality that a map asks for up, and this one squeezes no picture: the
// physical size is the screen's. A pass with a map has larger fragments instead (native::render::ShadingRates), of two or four
// pixels a side where half the quality or a quarter will do. A layered pass, or one of eight samples, has full quality.
//
// The rule from a map's samples to its fragments is bestQuality and fragmentSizes of https://github.com/yzddmr6/onepluspad-2pro-macos
// 89c1b8070849474b7cccdcb1537f1748e88b43a6, userland/metal/driver/States.mm (BSD-2-Clause-Patent; tooling/metal/UPSTREAM).

static constexpr NSUInteger kDirectRateMapLayers = 2;
static constexpr NSUInteger kDirectRateMapExtent = 16384;   // a texture's largest side, and the parameter data's

// The logarithm of the fragments' pixels for each texel along `size` pixels. The samples lie from edge to edge, one apart.
static std::vector<uint8_t> directFragmentSizes(std::span<const float> samples, NSUInteger size)
{
    constexpr NSUInteger texel = native::render::ShadingRates::texel;
    const float apart = float(samples.size() - 1) / float(size);
    const auto quality = [&](float place) {
        const size_t left = std::min(size_t(place), samples.size() - 1), right = std::min(left + 1, samples.size() - 1);
        return std::lerp(samples[left], samples[right], place - float(left));
    };
    std::vector<uint8_t> sizes((size + texel - 1) / texel);
    for (size_t i = 0; i < sizes.size(); ++i) {
        const float from = float(i * texel) * apart, to = float(std::min((i + 1) * texel, size)) * apart;
        // The best quality in the texel; what is no number asks for all of it.
        bool half = quality(from) <= 0.5f && quality(to) <= 0.5f, quarter = quality(from) <= 0.25f && quality(to) <= 0.25f;
        for (size_t k = size_t(std::ceil(from)); float(k) < to; ++k) {
            half &= samples[k] <= 0.5f;
            quarter &= samples[k] <= 0.25f;
        }
        sizes[i] = quarter ? 2 : half ? 1 : 0;
    }
    return sizes;
}

@interface NAMDirectRateMap : NAMDirectObject <MTLRasterizationRateMap> {
@public
    MTLSize _screen;
    NSUInteger _layers;
    NAMDirectBuffer* _rates;   // nil: a fragment for each pixel
    uint32_t _across, _down, _pitch;
}
@end

@implementation NAMDirectRateMap
- (MTLSize)screenSize { return _screen; }
- (MTLSize)physicalGranularity { return MTLSizeMake(32, 32, 1); }   // of Apple's GPUs, and of the parameter data
- (NSUInteger)layerCount { return _layers; }
- (MTLSize)physicalSizeForLayer:(NSUInteger)layer
{
    return layer < _layers ? MTLSizeMake(_screen.width, _screen.height, 1) : MTLSizeMake(0, 0, 0);
}
- (MTLCoordinate2D)mapScreenToPhysicalCoordinates:(MTLCoordinate2D)coordinates forLayer:(NSUInteger)layer { (void)layer; return coordinates; }
- (MTLCoordinate2D)mapPhysicalToScreenCoordinates:(MTLCoordinate2D)coordinates forLayer:(NSUInteger)layer { (void)layer; return coordinates; }
- (MTLSizeAndAlign)parameterBufferSizeAndAlign
{
    return {piano_direct_rate_map(uint32_t(_screen.width), uint32_t(_screen.height), uint32_t(_layers), nullptr, 0), 4};
}
- (void)copyParameterDataToBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset
{
    auto* const bytes = static_cast<uint8_t*>(buffer.contents);
    if (!bytes || offset > buffer.length ||
        !piano_direct_rate_map(uint32_t(_screen.width), uint32_t(_screen.height), uint32_t(_layers), bytes + offset, buffer.length - offset))
        piano::direct::record_failure(piano::direct::FailureReason::creation_buffer_refused,
                                      "op=copyParameterDataToBuffer detail=no room for a rate map's parameter data");
}
@end

static NAMDirectRateMap* directRateMap(id<MTLDevice> device, MTLRasterizationRateMapDescriptor* descriptor)
{
    const MTLSize screen = descriptor.screenSize;
    const NSUInteger layers = descriptor.layerCount;
    if (!screen.width || !screen.height || screen.width > kDirectRateMapExtent || screen.height > kDirectRateMapExtent)
        throw std::invalid_argument("a rasterization rate map for " + std::to_string(screen.width) + " by " + std::to_string(screen.height) + " pixels");
    if (!layers || layers > kDirectRateMapLayers)
        throw std::invalid_argument("a rasterization rate map of " + std::to_string(layers) + " layers");
    for (NSUInteger i = 0; i < layers; ++i) {
        const MTLSize samples = [descriptor layerAtIndex:i].sampleCount;
        if (!samples.width || !samples.height)
            throw std::invalid_argument("a rasterization rate map with a layer of no samples");
    }

    auto* map = [NAMDirectRateMap new];
    map.device = device;
    map.label = descriptor.label;
    map->_screen = MTLSizeMake(screen.width, screen.height, 1);
    map->_layers = layers;
    // A pass that draws one layer has the first one's rates.
    MTLRasterizationRateLayerDescriptor* layer = [descriptor layerAtIndex:0];
    const auto across = directFragmentSizes({layer.horizontalSampleStorage, layer.sampleCount.width}, screen.width);
    const auto down = directFragmentSizes({layer.verticalSampleStorage, layer.sampleCount.height}, screen.height);
    const auto coarse = [](uint8_t size) { return size != 0; };
    if (!std::ranges::any_of(across, coarse) && !std::ranges::any_of(down, coarse))
        return map;
    constexpr size_t step = native::render::ShadingRates::pitch_alignment;
    const size_t pitch = (across.size() + step - 1) / step * step;
    map->_rates = (NAMDirectBuffer*)[device newBufferWithLength:pitch * down.size() options:MTLResourceStorageModeShared];
    auto* const texels = static_cast<uint8_t*>(map->_rates.contents);
    if (!texels)
        throw std::runtime_error("no memory for a rasterization rate map");
    for (size_t y = 0; y < down.size(); ++y)
        for (size_t x = 0; x < across.size(); ++x) {
            // This GPU has no fragments of four pixels by one.
            const auto width = std::min<uint8_t>(across[x], down[y] + 1), height = std::min<uint8_t>(down[y], across[x] + 1);
            texels[y * pitch + x] = uint8_t(width << 2 | height);
        }
    map->_across = u32(across.size());
    map->_down = u32(down.size());
    map->_pitch = u32(pitch);
    return map;
}
