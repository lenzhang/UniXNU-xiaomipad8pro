/* SPDX-License-Identifier: MIT */

#if __has_include("DirectFailureAccounting.hpp")
#include "DirectFailureAccounting.hpp"
#else
namespace piano::direct {
enum class FailureReason : uint32_t {
    dispatch_no_air_source = 0,
    dispatch_engine_missing,
    dispatch_size_limit,
    dispatch_variant_failed,
    dispatch_buffer_unbindable,
    dispatch_texture_unbindable,
    dispatch_sampler_unbindable,
    dispatch_indirect_unbindable,
    dispatch_validate_failed,
    selector_fallthrough,
    creation_heap_refused,
    creation_buffer_refused,
    creation_texture_refused,
    creation_accel_struct_refused,
    command_buffer_failed,
    present_failed,
    device_open_failed,
    count,
};
inline const char *failure_reason_name(FailureReason) noexcept { return "direct_failure"; }
inline const char *storage_mode_name(uint64_t) noexcept { return "unknown"; }
inline const char *texture_type_name(uint64_t) noexcept { return "unknown"; }
inline void classify_variant_failure(const char *what, char *out, size_t cap) noexcept
{
    if (out && cap)
        snprintf(out, cap, "class=compiler_error feature=unknown detail=%.180s", what ? what : "unknown");
}
inline void record_failure(FailureReason, const char *) noexcept {}
} // namespace piano::direct
#endif

struct DirectPipelineFailure {
    bool failed = false;
    piano::direct::FailureReason reason = piano::direct::FailureReason::dispatch_no_air_source;
    char detail[256]{};
};

static const char *directSessionFailureDetail(char *buf, size_t cap)
{
#ifdef PIANO_DIRECT_HAS_SESSION_ERROR
    copyDirectSessionError(buf, cap);
    if (buf[0] != '\0')
        return buf;
#else
    (void)buf;
    (void)cap;
#endif
    return "engine_unavailable";
}

static uint64_t directBufferStorageMode(NBBuffer *buffer)
{
    if (!buffer)
        return UINT64_MAX;
    if ([(id)buffer respondsToSelector:@selector(storageMode)])
        return static_cast<uint64_t>([(id<MTLBuffer>)buffer storageMode]);
    return UINT64_MAX;
}

template <typename Descriptor>
static uint64_t directTextureDescriptorType(const Descriptor& desc)
{
    if constexpr (requires { desc.type; })
        return desc.type;
    else
        return 2; // MTLTextureType2D
}

template <typename Descriptor>
static uint64_t directTextureDescriptorUsage(const Descriptor& desc)
{
    if constexpr (requires { desc.usage; })
        return desc.usage;
    else
        return 0;
}

template <typename Descriptor>
static uint64_t directTextureDescriptorStorageMode(const Descriptor& desc)
{
    if constexpr (requires { desc.options; })
        return (desc.options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift;
    else
        return UINT64_MAX;
}

// A Metal pipeline does not fix its local size. Cache each AIR translation by
// the local size the app actually dispatches, including failed translations.
struct DirectPipeline {
    struct VariantEntry {
        direct::Pipeline pipeline;
        piano::direct::FailureReason reason = piano::direct::FailureReason::dispatch_variant_failed;
        std::string error;
    };
    NSData *air;
    std::string entry;
    std::vector<DirectConstant> constants;
    std::mutex lock;
    std::map<direct::Size, VariantEntry> variants;

    direct::Pipeline variant(direct::Size local,
                             piano::direct::FailureReason *reasonOut,
                             char *errorOut, size_t errorCap)
    {
        auto *engine = directEngine();
        if (!engine) {
            if (reasonOut)
                *reasonOut = piano::direct::FailureReason::dispatch_engine_missing;
            if (errorOut && errorCap) {
                char sessionErr[192]{};
                const char *cause = directSessionFailureDetail(sessionErr, sizeof(sessionErr));
                snprintf(errorOut, errorCap, "op=variant entry=%.64s cause=%.150s",
                         entry.c_str(), cause);
            }
            return {};
        }
        std::lock_guard guard(lock);
        auto [found, inserted] = variants.try_emplace(local);
        if (inserted) {
            std::vector<direct::FunctionConstant> values;
            for (const auto& constant : constants)
                values.push_back({constant.index, constant.type, constant.bytes, constant.name});
            try {
                auto pipeline = engine->new_pipeline({(const std::byte *)air.bytes, air.length},
                                                     entry, local, values);
                if (pipeline.uses_ray_intersection() ? directRayTracing() : directComputeEnabled()) {
                    found->second.pipeline = std::move(pipeline);
                } else {
                    found->second.reason = piano::direct::FailureReason::dispatch_variant_failed;
                    char buf[256];
                    snprintf(buf, sizeof(buf), "op=variant entry=%.64s class=feature_disabled feature=%s",
                             entry.c_str(),
                             pipeline.uses_ray_intersection() ? "ray_intersection" : "compute_disabled");
                    found->second.error = buf;
                }
            } catch (const std::exception& failure) {
                // Record the compiler/AIR failure class so dispatch fails the
                // command buffer instead of falling back to Vulkan.
                found->second.reason = piano::direct::FailureReason::dispatch_variant_failed;
                char classified[256];
                piano::direct::classify_variant_failure(failure.what(), classified, sizeof(classified));
                char buf[320];
                snprintf(buf, sizeof(buf), "op=variant entry=%.64s %.230s", entry.c_str(), classified);
                found->second.error = buf;
            }
        }
        if (!found->second.pipeline) {
            if (reasonOut)
                *reasonOut = found->second.reason;
            if (errorOut && errorCap) {
                snprintf(errorOut, errorCap, "%s",
                         found->second.error.empty()
                             ? "op=variant class=compiler_error feature=unknown"
                             : found->second.error.c_str());
            }
        }
        return found->second.pipeline;
    }

    direct::Pipeline variant(direct::Size local)
    {
        piano::direct::FailureReason reason = piano::direct::FailureReason::dispatch_variant_failed;
        char detail[320]{};
        auto compiled = variant(local, &reason, detail, sizeof(detail));
        if (!compiled)
            piano::direct::record_failure(reason, detail);
        return compiled;
    }
};

static std::shared_ptr<DirectPipeline> directPipeline(NBFunction *function,
                                                      DirectPipelineFailure *failureOut = nullptr)
{
    if (failureOut)
        *failureOut = {};
    if (!function || function.functionType != MTLFunctionTypeKernel)
        return {};
    const char *entry = (function.bitcodeName ?: function.name).UTF8String;
    if (!directSessionAvailable()) {
        if (failureOut) {
            char sessionErr[192]{};
            const char *cause = directSessionFailureDetail(sessionErr, sizeof(sessionErr));
            failureOut->failed = true;
            failureOut->reason = piano::direct::FailureReason::dispatch_engine_missing;
            snprintf(failureOut->detail, sizeof(failureOut->detail),
                     "op=pipeline entry=%.64s cause=%.140s", entry ? entry : "unknown", cause);
        }
        return {};
    }
    NSData *air = function.library.rawAir ?: functionBitcode(function);
    if (!air || !entry) {
        if (failureOut) {
            failureOut->failed = true;
            failureOut->reason = piano::direct::FailureReason::dispatch_no_air_source;
            snprintf(failureOut->detail, sizeof(failureOut->detail),
                     "op=pipeline entry=%.64s cause=%s",
                     entry ? entry : "missing",
                     !air ? "archive_only_or_no_air" : "missing_entry_name");
        }
        return {};
    }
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

static direct::Buffer directBuffer(NBBuffer *buffer, const char **causeOut = nullptr)
{
    auto *engine = directEngine();
    if (!engine) {
        if (causeOut) *causeOut = "engine_unavailable";
        return {};
    }
    if (!buffer) {
        if (causeOut) *causeOut = "missing_buffer";
        return {};
    }
    const uint64_t address = nmb_buffer_direct_address(buffer.handle);
    if (!address) {
        if (causeOut) *causeOut = "no_direct_address";
        return {};
    }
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

static direct::Texture2D directTexture(NBTexture *texture, const char **causeOut = nullptr)
{
    auto *engine = directEngine();
    if (!engine) {
        if (causeOut) *causeOut = "engine_unavailable";
        return {};
    }
    if (!texture) {
        if (causeOut) *causeOut = "missing_texture";
        return {};
    }
    if (texture.pvrtc) {
        if (causeOut) *causeOut = "pvrtc";
        return {};
    }
    const auto format = directFormat((MTLPixelFormat)texture.descriptor.format);
    if (!format) {
        if (causeOut) *causeOut = "unsupported_pixel_format";
        return {};
    }
    NativeAdrenoDirectImage image{};
    if (!directImageLookup(nmb_texture_direct_image(texture.handle), &image)) {
        if (causeOut) *causeOut = "no_direct_image";
        return {};
    }
    if (image.metal_format != texture.descriptor.format ||
        image.width != texture.descriptor.width || image.height != texture.descriptor.height) {
        if (causeOut) *causeOut = "image_descriptor_mismatch";
        return {};
    }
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

static std::optional<direct::Sampler> directSampler(NBSampler *sampler, const char **causeOut = nullptr)
{
    if (!sampler) {
        if (causeOut) *causeOut = "missing_sampler";
        return {};
    }
    const auto desc = sampler.descriptor;
    const auto s = directAddress(desc.s_address), t = directAddress(desc.t_address);
    if (!s || !t) {
        if (causeOut) *causeOut = "unsupported_address_mode";
        return {};
    }
    if (desc.max_anisotropy > 1) {
        if (causeOut) *causeOut = "max_anisotropy";
        return {};
    }
    if (desc.lod_min > 0 || desc.lod_max < 0) {
        if (causeOut) *causeOut = "unsupported_lod_clamp";
        return {};
    }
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
                char detail[256];
                snprintf(detail, sizeof(detail), "op=submit detail=%.220s", failure.what());
                piano::direct::record_failure(piano::direct::FailureReason::command_buffer_failed, detail);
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
    piano::direct::FailureReason lastFailureReason = piano::direct::FailureReason::count;
    char lastFailure[384]{};

    void recordFailure(piano::direct::FailureReason reason, const char *detail)
    {
        lastFailureReason = reason;
        snprintf(lastFailure, sizeof(lastFailure), "Direct compute failure (%s): %.280s",
                 piano::direct::failure_reason_name(reason),
                 (detail && *detail) ? detail : "unknown");
        piano::direct::record_failure(reason, detail);
    }

    // The Rust scheduler owns one reference from encoding to completion.
    // An intervening command cuts the run simply by clearing 'batch'.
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
            if (!engine) {
                piano::direct::record_failure(piano::direct::FailureReason::command_buffer_failed,
                                              "op=submit cause=engine_missing");
                return false;
            }
            if (!engine->wait(engine->submit(*next))) {
                piano::direct::record_failure(piano::direct::FailureReason::command_buffer_failed,
                                              "op=wait cause=fence_timeout");
                return false;
            }
            return true;
        });
        if (queued == 1)
            batch = std::move(next);
        return queued;
    }

    int dispatch(NmbEncoder *encoder, const std::array<uint64_t, 3>& size,
                 const std::array<uint64_t, 3>& group, bool threads,
                 NBBuffer *indirect = nil, size_t indirect_offset = 0)
    {
        lastFailureReason = piano::direct::FailureReason::count;
        lastFailure[0] = '\0';

        auto candidate = pipeline.directSource;
        if (!candidate) {
#ifdef PIANO_FRONTEND_HAS_DIRECT_FAILURE_FIELDS
            if (pipeline && pipeline.hasDirectFailure) {
                const auto reason = static_cast<piano::direct::FailureReason>(pipeline.directFailureReason);
                const char *detail = pipeline.directFailureDetail.UTF8String;
                recordFailure(reason, detail ?: "op=dispatch cause=pipeline_unavailable");
                return 0;
            }
#endif
            if (!directSessionAvailable()) {
                char sessionErr[192]{};
                char detail[256];
                const char *cause = directSessionFailureDetail(sessionErr, sizeof(sessionErr));
                snprintf(detail, sizeof(detail), "op=dispatch cause=%.180s", cause);
                recordFailure(piano::direct::FailureReason::dispatch_engine_missing, detail);
                return 0;
            }
            recordFailure(piano::direct::FailureReason::dispatch_no_air_source,
                          pipeline ? "op=dispatch cause=archive_only_or_no_air"
                                   : "op=dispatch cause=missing_pipeline");
            return 0;
        }
        const char *entry = candidate->entry.c_str();
        auto *engine = directEngine();
        if (!engine) {
            char sessionErr[192]{};
            char detail[256];
            const char *cause = directSessionFailureDetail(sessionErr, sizeof(sessionErr));
            snprintf(detail, sizeof(detail), "op=dispatch entry=%.64s cause=%.140s", entry, cause);
            recordFailure(piano::direct::FailureReason::dispatch_engine_missing, detail);
            return 0;
        }

        auto catchReason = piano::direct::FailureReason::dispatch_validate_failed;
        char catchContext[160]{};
        snprintf(catchContext, sizeof(catchContext), "op=validate entry=%.64s", entry);

        try {
            direct::Size local{}, grid{};
            for (unsigned axis = 0; axis < 3; ++axis) {
                if (!group[axis] || group[axis] > UINT32_MAX || size[axis] > UINT32_MAX) {
                    char detail[256];
                    snprintf(detail, sizeof(detail),
                             "op=dispatch entry=%.64s grid=%llux%llux%llu group=%llux%llux%llu cause=axis_zero_or_overflow",
                             entry,
                             (unsigned long long)size[0], (unsigned long long)size[1], (unsigned long long)size[2],
                             (unsigned long long)group[0], (unsigned long long)group[1], (unsigned long long)group[2]);
                    recordFailure(piano::direct::FailureReason::dispatch_size_limit, detail);
                    return 0;
                }
                local[axis] = uint32_t(group[axis]);
                grid[axis] = uint32_t(size[axis]);
            }
            const NSUInteger maxThreads = [(id<MTLComputePipelineState>)pipeline maxTotalThreadsPerThreadgroup];
            if (uint64_t(local[0]) * local[1] > UINT32_MAX ||
                uint64_t(local[0]) * local[1] * local[2] > maxThreads) {
                char detail[256];
                snprintf(detail, sizeof(detail),
                         "op=dispatch entry=%.64s group=%ux%ux%u max_threads=%lu cause=exceeds_max_threads",
                         entry, local[0], local[1], local[2], (unsigned long)maxThreads);
                recordFailure(piano::direct::FailureReason::dispatch_size_limit, detail);
                return 0;
            }
            piano::direct::FailureReason variantReason = piano::direct::FailureReason::dispatch_variant_failed;
            char variantDetail[320]{};
            auto native = candidate->variant(local, &variantReason, variantDetail, sizeof(variantDetail));
            if (!native) {
                recordFailure(variantReason, variantDetail);
                return 0;
            }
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
                const uint64_t storage = directBufferStorageMode(slot.buffer);
                const char *storageName = slot.bytes.length
                    ? "inline"
                    : (slot.buffer ? piano::direct::storage_mode_name(storage) : "none");
                catchReason = piano::direct::FailureReason::dispatch_buffer_unbindable;
                snprintf(catchContext, sizeof(catchContext),
                         "op=dispatch entry=%.48s slot=%u storage=%s offset=%zu",
                         entry, index, storageName, slot.offset);
                const char *cause = "missing_buffer";
                direct::Buffer buffer;
                if (slot.bytes.length) {
                    buffer = engine->new_buffer(slot.bytes.length);
                    memcpy(buffer.contents().data(), slot.bytes.bytes, slot.bytes.length);
                } else if (slot.buffer) {
                    buffer = directBuffer(slot.buffer, &cause);
                }
                if (!buffer || slot.offset >= buffer.size()) {
                    const size_t bufSize = buffer ? buffer.size()
                                                  : (slot.buffer ? [(id<MTLBuffer>)slot.buffer length] : 0);
                    if (buffer)
                        cause = "offset_out_of_range";
                    char detail[256];
                    snprintf(detail, sizeof(detail),
                             "op=dispatch entry=%.48s slot=%u storage=%s offset=%zu size=%zu cause=%s",
                             entry, index, storageName, slot.offset, bufSize, cause);
                    recordFailure(piano::direct::FailureReason::dispatch_buffer_unbindable, detail);
                    return 0;
                }
                work.bindings.push_back({index, buffer, slot.offset, buffer.size() - slot.offset});
            }
            for (unsigned index = 0; index < textures.size(); ++index) {
                if (!work.pipeline.uses_texture(index))
                    continue;
                NBTexture *tex = textures[index];
                const uint64_t texType = tex ? directTextureDescriptorType(tex.descriptor) : UINT64_MAX;
                const uint64_t texFormat = tex ? tex.descriptor.format : 0;
                const uint64_t texUsage = tex ? directTextureDescriptorUsage(tex.descriptor) : 0;
                const uint64_t texStorage = tex ? directTextureDescriptorStorageMode(tex.descriptor) : UINT64_MAX;
                catchReason = piano::direct::FailureReason::dispatch_texture_unbindable;
                snprintf(catchContext, sizeof(catchContext),
                         "op=dispatch entry=%.40s slot=%u type=%s format=%llu usage=0x%llx storage=%s",
                         entry, index,
                         tex ? piano::direct::texture_type_name(texType) : "none",
                         (unsigned long long)texFormat, (unsigned long long)texUsage,
                         tex ? piano::direct::storage_mode_name(texStorage) : "none");
                const char *cause = "missing_texture";
                auto texture = directTexture(tex, &cause);
                if (!texture) {
                    char detail[256];
                    snprintf(detail, sizeof(detail), "%s cause=%s", catchContext, cause);
                    recordFailure(piano::direct::FailureReason::dispatch_texture_unbindable, detail);
                    return 0;
                }
                work.textures.push_back({index, std::move(texture)});
            }
            for (unsigned index = 0; index < samplers.size(); ++index) {
                if (!work.pipeline.uses_sampler(index))
                    continue;
                NBSampler *samp = samplers[index];
                const char *cause = "missing_sampler";
                auto sampler = directSampler(samp, &cause);
                if (!sampler) {
                    char detail[256];
                    if (samp) {
                        const auto d = samp.descriptor;
                        snprintf(detail, sizeof(detail),
                                 "op=dispatch entry=%.48s slot=%u s=%llu t=%llu aniso=%llu lod=%.2f/%.2f cause=%s",
                                 entry, index, (unsigned long long)d.s_address, (unsigned long long)d.t_address,
                                 (unsigned long long)d.max_anisotropy, d.lod_min, d.lod_max, cause);
                    } else {
                        snprintf(detail, sizeof(detail), "op=dispatch entry=%.48s slot=%u cause=%s",
                                 entry, index, cause);
                    }
                    recordFailure(piano::direct::FailureReason::dispatch_sampler_unbindable, detail);
                    return 0;
                }
                work.samplers.push_back({index, *sampler});
            }
            if (indirect) {
                const uint64_t storage = directBufferStorageMode(indirect);
                const char *storageName = piano::direct::storage_mode_name(storage);
                catchReason = piano::direct::FailureReason::dispatch_indirect_unbindable;
                snprintf(catchContext, sizeof(catchContext),
                         "op=dispatch_indirect entry=%.48s storage=%s offset=%zu",
                         entry, storageName, indirect_offset);
                const char *cause = "no_direct_address";
                work.indirect = directBuffer(indirect, &cause);
                if (!*work.indirect) {
                    char detail[256];
                    snprintf(detail, sizeof(detail), "%s size=%lu cause=%s",
                             catchContext, (unsigned long)[(id<MTLBuffer>)indirect length], cause);
                    recordFailure(piano::direct::FailureReason::dispatch_indirect_unbindable, detail);
                    return 0;
                }
                work.indirect_offset = indirect_offset;
            }
            catchReason = piano::direct::FailureReason::dispatch_validate_failed;
            snprintf(catchContext, sizeof(catchContext), "op=validate entry=%.64s", entry);
            engine->validate(work);
            const int queued = append(encoder, std::move(work));
            if (queued != 1) {
                char detail[256];
                snprintf(detail, sizeof(detail), "op=enqueue entry=%.64s status=%d", entry, queued);
                recordFailure(piano::direct::FailureReason::command_buffer_failed, detail);
            }
            return queued;
        } catch (const std::exception& failure) {
            char detail[288];
            snprintf(detail, sizeof(detail), "%s detail=%.140s", catchContext, failure.what());
            recordFailure(catchReason, detail);
            return 0;
        }
    }
};
