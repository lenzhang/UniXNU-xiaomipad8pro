/* SPDX-License-Identifier: MIT */

// A Metal pipeline does not fix its local size. Cache each AIR translation by
// the local size the app actually dispatches, including failed translations.
struct DirectPipeline {
    NSData *air;
    std::string entry;
    std::vector<DirectConstant> constants;
    std::mutex lock;
    std::map<direct::Size, direct::Pipeline> variants;

    direct::Pipeline variant(direct::Size local)
    {
        auto *engine = directEngine();
        if (!engine)
            return {};
        std::lock_guard guard(lock);
        auto [found, inserted] = variants.try_emplace(local);
        if (inserted) {
            std::vector<direct::FunctionConstant> values;
            for (const auto& constant : constants)
                values.push_back({constant.index, constant.type, constant.bytes, constant.name});
            try {
                auto pipeline = engine->new_pipeline({(const std::byte *)air.bytes, air.length},
                                                     entry, local, values);
                if (pipeline.uses_ray_intersection() ? directRayTracing() : directComputeEnabled())
                    found->second = std::move(pipeline);
            } catch (const std::exception&) {
                // Archive-only and unsupported AIR still have their Vulkan pipeline.
            }
        }
        return found->second;
    }
};

static std::shared_ptr<DirectPipeline> directPipeline(NBFunction *function)
{
    if (!directSessionAvailable() || function.functionType != MTLFunctionTypeKernel)
        return {};
    NSData *air = function.library.rawAir ?: functionBitcode(function);
    const char *entry = (function.bitcodeName ?: function.name).UTF8String;
    if (!air || !entry)
        return {};
    auto pipeline = std::make_shared<DirectPipeline>();
    pipeline->air = air;
    pipeline->entry = entry;
    pipeline->constants = function.directConstants;
    return pipeline;
}

static std::shared_ptr<const void> directOwner(id object)
{
    return {(__bridge_retained const void *)object, [](const void *pointer) { CFRelease(pointer); }};
}

static direct::Buffer directBuffer(NBBuffer *buffer)
{
    auto *engine = directEngine();
    if (!engine || !buffer)
        return {};
    const uint64_t address = nmb_buffer_direct_address(buffer.handle);
    if (!address)
        return {};
    return engine->borrow_buffer(address, [(id<MTLBuffer>)buffer length], directOwner(buffer));
}

static std::optional<direct::PixelFormat> directFormat(MTLPixelFormat format)
{
    using Format = direct::PixelFormat;
    switch (format) {
    case MTLPixelFormatRGBA8Unorm: return Format::rgba8_unorm;
    case MTLPixelFormatBGRA8Unorm: return Format::bgra8_unorm;
    case MTLPixelFormatR32Float: return Format::r32_float;
    case MTLPixelFormatRGBA16Float: return Format::rgba16_float;
    case MTLPixelFormatRGBA32Float: return Format::rgba32_float;
    case MTLPixelFormatR32Uint: return Format::r32_uint;
    case MTLPixelFormatR32Sint: return Format::r32_sint;
    case MTLPixelFormatR16Float: return Format::r16_float;
    case MTLPixelFormatR16Uint: return Format::r16_uint;
    case MTLPixelFormatRG16Float: return Format::rg16_float;
    case MTLPixelFormatRGBA8Uint: return Format::rgba8_uint;
    default: return {};
    }
}

static direct::Texture2D directTexture(NBTexture *texture)
{
    auto *engine = directEngine();
    if (!engine || !texture || texture.pvrtc)
        return {};
    const auto format = directFormat((MTLPixelFormat)texture.descriptor.format);
    NativeAdrenoDirectImage image{};
    if (!format ||
        !directImageLookup(nmb_texture_direct_image(texture.handle), &image) ||
        image.metal_format != texture.descriptor.format ||
        image.width != texture.descriptor.width || image.height != texture.descriptor.height)
        return {};
    return engine->borrow_texture_2d(*format, image, directOwner(texture));
}

static std::optional<direct::SamplerAddress> directAddress(uint64_t address)
{
    using Mode = direct::SamplerAddress;
    switch (address) {
    case MTLSamplerAddressModeClampToEdge: return Mode::clamp_to_edge;
    case MTLSamplerAddressModeRepeat: return Mode::repeat;
    case MTLSamplerAddressModeMirrorRepeat: return Mode::mirror_repeat;
    case MTLSamplerAddressModeClampToZero: return Mode::clamp_to_zero;
    default: return {};
    }
}

static std::optional<direct::Sampler> directSampler(NBSampler *sampler)
{
    if (!sampler)
        return {};
    const auto desc = sampler.descriptor;
    const auto s = directAddress(desc.s_address), t = directAddress(desc.t_address);
    if (!s || !t || desc.max_anisotropy > 1 || desc.lod_min > 0 || desc.lod_max < 0)
        return {};
    using Filter = direct::SamplerFilter;
    return direct::Sampler{desc.min_filter ? Filter::linear : Filter::nearest,
                           desc.mag_filter ? Filter::linear : Filter::nearest,
                           *s, *t, desc.normalized != 0};
}

static int enqueueDirect(NmbEncoder *encoder, std::function<bool()> task)
{
    using Task = std::function<bool()>;
    auto *lease = new Task(std::move(task));
    return nmb_compute_direct(encoder, reinterpret_cast<uintptr_t>(lease),
        [](uintptr_t context) -> bool {
            try {
                return (*reinterpret_cast<Task *>(context))();
            } catch (const std::exception& failure) {
                fprintf(stderr, "native-metal: direct GPU work failed: %s\n", failure.what());
                return false;
            }
        },
        [](uintptr_t context) { delete reinterpret_cast<Task *>(context); });
}

struct DirectEncoder {
    struct Slot {
        NBBuffer *buffer = nil;
        NSData *bytes = nil;
        size_t offset = 0;
        std::shared_ptr<const direct::rt::AccelerationStructure> acceleration;
    };
    std::array<Slot, direct::buffer_slots> buffers;
    std::array<NBTexture *, direct::texture_slots> textures{};
    std::array<NBSampler *, direct::sampler_slots> samplers{};
    std::array<size_t, direct::buffer_slots> threadgroup{};
    NBComputePipeline *pipeline = nil;
    std::shared_ptr<direct::Engine::Batch> batch;

    // The Rust scheduler owns one reference from encoding to completion.
    // An intervening Vulkan command cuts the run simply by clearing 'batch'.
    int append(NmbEncoder *encoder, direct::Engine::Batch::Dispatch dispatch)
    {
        constexpr size_t batch_limit = 256;
        if (batch && batch->dispatches.size() < batch_limit) {
            batch->dispatches.push_back(std::move(dispatch));
            return 1;
        }

        auto next = std::make_shared<direct::Engine::Batch>();
        next->dispatches.push_back(std::move(dispatch));
        const int queued = enqueueDirect(encoder, [next] {
            auto *engine = directEngine();
            return engine && engine->wait(engine->submit(*next));
        });
        if (queued == 1)
            batch = std::move(next);
        return queued;
    }

    int dispatch(NmbEncoder *encoder, const std::array<uint64_t, 3>& size,
                 const std::array<uint64_t, 3>& group, bool threads,
                 NBBuffer *indirect = nil, size_t indirect_offset = 0)
    {
        auto candidate = pipeline.directSource;
        if (!candidate)
            return 0;
        auto *engine = directEngine();
        if (!engine)
            return 0;

        try {
            direct::Size local{}, grid{};
            for (unsigned axis = 0; axis < 3; ++axis) {
                if (!group[axis] || group[axis] > UINT32_MAX || size[axis] > UINT32_MAX)
                    return 0;
                local[axis] = uint32_t(group[axis]);
                grid[axis] = uint32_t(size[axis]);
            }
            if (uint64_t(local[0]) * local[1] > UINT32_MAX ||
                uint64_t(local[0]) * local[1] * local[2] > [(id<MTLComputePipelineState>)pipeline maxTotalThreadsPerThreadgroup])
                return 0;
            auto native = candidate->variant(local);
            if (!native)
                return 0;
            direct::Engine::Batch::Dispatch work{};
            work.pipeline = std::move(native);
            work.groups = grid;
            work.threads = threads;
            for (unsigned index = 0; index < buffers.size(); ++index) {
                const auto& slot = buffers[index];
                if (threadgroup[index])
                    work.threadgroup.push_back({index, threadgroup[index]});
                if (!(work.pipeline.buffer_mask() & (1u << index)))
                    continue;
                if (slot.acceleration) {
                    work.bindings.push_back(slot.acceleration->bind(index));
                    continue;
                }
                direct::Buffer buffer;
                if (slot.bytes.length) {
                    buffer = engine->new_buffer(slot.bytes.length);
                    memcpy(buffer.contents().data(), slot.bytes.bytes, slot.bytes.length);
                } else if (slot.buffer) {
                    buffer = directBuffer(slot.buffer);
                }
                if (!buffer || slot.offset >= buffer.size())
                    return 0;
                work.bindings.push_back({index, buffer, slot.offset, buffer.size() - slot.offset});
            }
            for (unsigned index = 0; index < textures.size(); ++index) {
                if (!work.pipeline.uses_texture(index))
                    continue;
                auto texture = directTexture(textures[index]);
                if (!texture)
                    return 0;
                work.textures.push_back({index, std::move(texture)});
            }
            for (unsigned index = 0; index < samplers.size(); ++index) {
                if (!work.pipeline.uses_sampler(index))
                    continue;
                auto sampler = directSampler(samplers[index]);
                if (!sampler)
                    return 0;
                work.samplers.push_back({index, *sampler});
            }
            if (indirect) {
                work.indirect = directBuffer(indirect);
                if (!*work.indirect)
                    return 0;
                work.indirect_offset = indirect_offset;
            }
            engine->validate(work);
            return append(encoder, std::move(work));
        } catch (const std::exception&) {
            // No native work was submitted. Keep the original Vulkan dispatch.
            return 0;
        }
    }
};
