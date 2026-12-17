/* SPDX-License-Identifier: MIT */
// Keep the standalone graphics compiler intact. The unified target wraps its
// native compile callback so it can restore Mesa's opaque variant data.
#include "../gfx/DirectGraphicsCompiler.c"

#include "util/blob.h"

const void *piano_render_cache_read(size_t *length);
void piano_render_cache_write(const void *data, size_t length);
bool piano_render_cache_miss(void);
struct gfx_native *piano_render_compile_native(const struct gfx_air_stage *vs,
                                               const struct gfx_air_stage *fs,
                                               const uint64_t xr[2], const char **error);

enum { render_cache_schema = 1, max_variant_bytes = 16u << 20 };

// Mesa's native deserializer allocates from sizes in its serialized variant.
// Prove the encoded extents before passing a cached artifact to it.
static bool
check_variant_bytes(struct blob_reader *reader, bool binning, bool implicit_constants)
{
    struct ir3_shader_variant variant = {0};
    blob_copy_bytes(reader, VARIANT_CACHE_PTR(&variant), VARIANT_CACHE_SIZE);
    if (reader->overrun || !variant.info.size || variant.info.size % 128 ||
        variant.info.size > max_variant_bytes ||
        variant.inputs_count > ARRAY_SIZE(variant.inputs) ||
        variant.outputs_count > ARRAY_SIZE(variant.outputs) ||
        variant.num_sampler_prefetch > ARRAY_SIZE(variant.sampler_prefetch))
        return false;
    blob_skip_bytes(reader, variant.info.size);
    if (!binning)
        blob_skip_bytes(reader, sizeof(struct ir3_const_state));
    if (!implicit_constants) {
        const uint32_t dwords = blob_read_uint32(reader);
        if (dwords > max_variant_bytes / sizeof(uint32_t))
            return false;
        blob_skip_bytes(reader, (size_t)dwords * sizeof(uint32_t));
    }
    return !reader->overrun;
}

static bool
check_stage_bytes(const void *data, size_t length, bool vertex, bool implicit_constants)
{
    struct blob_reader reader;
    struct ir3_shader_key key;
    blob_reader_init(&reader, data, length);
    blob_copy_bytes(&reader, &key, sizeof(key));
    if (blob_read_uint32(&reader) != (vertex ? MESA_SHADER_VERTEX : MESA_SHADER_FRAGMENT) ||
        blob_read_uint32(&reader) > 1)
        return false;
    if (vertex && !ir3_has_binning_vs(&key))
        return false;
    if (!check_variant_bytes(&reader, false, implicit_constants) ||
        (vertex && !check_variant_bytes(&reader, true, implicit_constants)))
        return false;
    return reader.current == reader.end;
}

static struct gfx_native *
restore(const void *bytes, size_t length)
{
    struct blob_reader reader;
    blob_reader_init(&reader, bytes, length);
    if (blob_read_uint32(&reader) != render_cache_schema ||
        blob_read_uint32(&reader) != VARIANT_CACHE_SIZE ||
        blob_read_uint32(&reader) != sizeof(struct ir3_const_state))
        return NULL;

    struct gfx_native *native = calloc(1, sizeof(*native));
    if (!native)
        return NULL;
    const uint32_t ablate = gfx_get_compile_ablate_mask();
    const bool no_early_preamble = (ablate & PIANO_BRSP_ABLATE_A) != 0;
    const bool no_preamble = (ablate & PIANO_BRSP_ABLATE_B) != 0;
    const bool no_mergedregs = (ablate & PIANO_BRSP_ABLATE_F) != 0;

    glsl_type_singleton_init_or_ref();
    native->id.chip_id = 0x44050001;
    native->info = fd_dev_info(&native->id);
    if (no_early_preamble)
        native->info.props.has_early_preamble = false;
    const struct ir3_compiler_options options = {
        .disable_cache = true,
        .push_ubo_with_preamble = no_preamble ? false : native->info.props.load_shader_consts_via_preamble,
        .bindless_fb_read_descriptor = -1,
        .bindless_fb_read_slot = -1,
        .storage_16bit = native->info.props.storage_16bit,
        .storage_8bit = native->info.props.storage_8bit,
    };
    native->compiler = ir3_compiler_create(NULL, &native->id, &native->info, &options);
    if (!native->compiler) {
        glsl_type_singleton_decref();
        free(native);
        return NULL;
    }
    if (no_preamble)
        native->compiler->has_preamble = false;
    if (no_mergedregs)
        native->compiler->mergedregs = false;
    for (unsigned i = 0; i < ARRAY_SIZE(native->stages); ++i) {
        struct gfx_native_stage *stage = &native->stages[i];
        stage->data.idx = (int32_t)blob_read_uint32(&reader);
        stage->data.size = blob_read_uint32(&reader);
        const uint32_t stage_bytes = blob_read_uint32(&reader);
        const void *stage_blob = blob_read_bytes(&reader, stage_bytes);
        if (reader.overrun || !stage_bytes || stage_bytes > max_variant_bytes ||
            stage->data.size > GFX_MAX_UBO_DWORDS ||
            (stage->data.size && (stage->data.idx < 0 || stage->data.idx > 0x3fff)) ||
            !check_stage_bytes(stage_blob, stage_bytes, i == GFX_VERTEX,
                               native->info.props.load_shader_consts_via_preamble))
            goto invalid;
        struct blob_reader variant;
        blob_reader_init(&variant, stage_blob, stage_bytes);
        stage->variant = ir3_retrieve_variant(&variant, native->compiler, NULL);
        if (variant.overrun || variant.current != variant.end ||
            stage->variant->type != (i == GFX_VERTEX ? MESA_SHADER_VERTEX : MESA_SHADER_FRAGMENT) ||
            (i == GFX_VERTEX && !stage->variant->binning))
            goto invalid;
    }
    if (reader.current != reader.end)
        goto invalid;
    return native;

invalid:
    gfx_free_native(native);
    return NULL;
}

static void
store(const struct gfx_native *native)
{
    struct blob packed;
    blob_init(&packed);
    blob_write_uint32(&packed, render_cache_schema);
    blob_write_uint32(&packed, VARIANT_CACHE_SIZE);
    blob_write_uint32(&packed, sizeof(struct ir3_const_state));
    for (unsigned i = 0; i < ARRAY_SIZE(native->stages); ++i) {
        const struct gfx_native_stage *stage = &native->stages[i];
        struct blob variant;
        blob_init(&variant);
        ir3_store_variant(&variant, stage->variant);
        if (variant.out_of_memory || variant.size > max_variant_bytes) {
            blob_finish(&variant);
            blob_finish(&packed);
            return;
        }
        blob_write_uint32(&packed, (uint32_t)stage->data.idx);
        blob_write_uint32(&packed, stage->data.size);
        blob_write_uint32(&packed, variant.size);
        blob_write_bytes(&packed, variant.data, variant.size);
        blob_finish(&variant);
    }
    if (!packed.out_of_memory && packed.size <= max_variant_bytes)
        piano_render_cache_write(packed.data, packed.size);
    blob_finish(&packed);
}

struct gfx_native *
piano_render_compile_native(const struct gfx_air_stage *vs, const struct gfx_air_stage *fs,
                            const uint64_t xr[2], const char **error)
{
    size_t length = 0;
    const void *cached = piano_render_cache_read(&length);
    if (cached) {
        struct gfx_native *native = restore(cached, length);
        if (native)
            return native;
    }

    if (!piano_render_cache_miss()) {
        *error = "Direct render binary archive native artifact is unavailable";
        return NULL;
    }
    struct gfx_native *native = gfx_compile_native(vs, fs, xr, error);
    if (native)
        store(native);
    return native;
}
