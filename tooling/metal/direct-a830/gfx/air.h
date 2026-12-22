/* SPDX-License-Identifier: MIT */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum gfx_stage { GFX_VERTEX, GFX_FRAGMENT };
enum gfx_resource_kind { GFX_BUFFER, GFX_BLOB, GFX_TEXTURE, GFX_SAMPLER, GFX_COMBINED,
                         GFX_ARGUMENTS, GFX_IMAGE_IDS, GFX_SAMPLER_IDS,
                         GFX_IMAGE_HEAP, GFX_SAMPLER_HEAP, GFX_INPUT_ATTACHMENT };
enum gfx_word_kind { GFX_ZERO, GFX_BASE_VERTEX_INSTANCE, GFX_TEXTURE_LEVELS, GFX_SAMPLER_WORD,
                     GFX_TEXTURE_ALPHA, GFX_TEXTURE_SWIZZLE, GFX_TEXTURE_FORMAT,
                     GFX_ROOT_ADDRESS, GFX_STATUS_ADDRESS, GFX_GUEST_BASE, GFX_LAYER_COUNT,
                     GFX_VERTEX_STRIDE };
enum { GFX_UNUSED = UINT32_MAX, GFX_PUSH_DWORDS = 32, GFX_BUFFER_SLOTS = 31,
       GFX_TEXTURE_SLOTS = 16, GFX_COLOR_SLOTS = 8, GFX_MAX_UBO_DWORDS = 16383 * 4 };

struct gfx_air_options {
    uint32_t samples;
    uint32_t color_formats[8]; /* MTLPixelFormat values */
    uint32_t depth_format;
    /* Vertex amplification: the pipeline's maxVertexAmplificationCount (1: none) and the count
     * this pipeline is compiled for, the value of [[amplification_count]] (a specialization). */
    uint32_t amplification_max, amplification_count;
};

struct gfx_air_resource {
    uint32_t set, binding, kind;
    uint32_t buffer, texture, sampler, sampler_word; /* texture is the MRT index for an input attachment. */
    uint32_t heap_index;
    float min_lod, max_lod, lod_bias;
    uint32_t anisotropy;
};

struct gfx_air_word {
    uint32_t offset, kind, slot, mask;
};

struct gfx_air_spec {
    uint32_t id, size;
    uint64_t value;
};

struct gfx_air_stage {
    const uint32_t *words;
    size_t word_count;
    const char *entry;
    const struct gfx_air_resource *resources;
    size_t resource_count;
    const struct gfx_air_word *push;
    size_t push_count;
    const struct gfx_air_word *arguments;
    size_t argument_count;
    const struct gfx_air_spec *spec;
    size_t spec_count;
    const uint8_t *blob;
    size_t blob_bytes;
    uint32_t bindings, writes, heap_slots, force_sample_shading;
    uint32_t attributes[16]; /* Linked vertex location to Metal attribute index. */
    /* Above 1: the stage belongs to an amplified pipeline. Its vertex stage reads
     * [[amplification_id]] from GFX_AMP_INDEX and adds GFX_AMP_LAYER to its render target
     * slice; a fragment stage reads the same index. Each amplification is a draw of its own. */
    uint32_t amplification;
    /* 1: the translator proved the function stores no memory of its own (no buffer, pointer,
     * texture or atomic write; the ExecutionStatus words its resident checks update are the
     * driver's). 0: it may write, the safe reading of a stage restored without the field. */
    uint32_t no_memory_writes;
    /* 1: colour attachment 0 is the pipeline's only one, so its blend may read the fragment
     * function's [[color(0), index(1)]]. 0: nothing reads that output, and the compiler drops it:
     * the hardware takes it through output 1, which is attachment 1's. */
    uint32_t second_output;
};

typedef int (*gfx_air_consumer)(void *, const struct gfx_air_stage *, const struct gfx_air_stage *);
int gfx_translate_air(const uint8_t *, size_t, const uint8_t *, size_t, const char *, const char *,
                      const struct gfx_air_options *, gfx_air_consumer, void *, char *, size_t);

/* Stage data is borrowed for the callback. Intended for host compile-only use. */
struct piano_direct_function_constant;
typedef int (*gfx_air_stage_consumer)(void *, const struct gfx_air_stage *);
int gfx_translate_stage_air(const uint8_t *, size_t, const char *, uint32_t stage,
                            const struct piano_direct_function_constant *, size_t,
                            gfx_air_stage_consumer, void *, char *, size_t);

#ifdef __cplusplus
}
#endif
