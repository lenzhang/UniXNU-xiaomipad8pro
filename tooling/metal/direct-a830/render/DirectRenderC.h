/* SPDX-License-Identifier: MIT */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct piano_render_engine piano_render_engine;
typedef struct piano_render_pipeline piano_render_pipeline;
typedef struct piano_render_buffer piano_render_buffer;
typedef struct piano_render_encoder piano_render_encoder;
typedef struct piano_render_commands piano_render_commands;

enum piano_render_status {
    PIANO_RENDER_OK = 0,
    PIANO_RENDER_INVALID = 1,
    PIANO_RENDER_FAILED = 2,
    PIANO_RENDER_OUT_OF_MEMORY = 3,
};

enum piano_render_mode {
    PIANO_RENDER_AUTO = 0,
    PIANO_RENDER_SYSMEM = 1,
    PIANO_RENDER_GMEM = 2,
};

enum piano_render_stage {
    PIANO_RENDER_VERTEX = 0,
    PIANO_RENDER_FRAGMENT = 1,
};

enum piano_render_index_type {
    PIANO_RENDER_NON_INDEXED = 0,
    PIANO_RENDER_INDEX_UINT16 = 1,
    PIANO_RENDER_INDEX_UINT32 = 2,
};

struct piano_render_constant {
    uint32_t index, metal_data_type;
    const void* bytes;
    size_t length;
    const char* name; /* NULL selects index. */
};

struct piano_render_shader {
    const void* bytes;
    size_t length;
    const char* entry;
    const struct piano_render_constant* constants;
    size_t constant_count;
};

struct piano_render_vertex_attribute {
    uint32_t format, offset, buffer_index; /* MTLVertexFormat, byte offset, Metal buffer slot. */
};

struct piano_render_vertex_layout {
    uint32_t stride, step_function, step_rate; /* MTLVertexStepFunction. */
};

struct piano_render_blend {
    uint8_t enabled, write_mask;
    uint8_t rgb_operation, alpha_operation;
    uint8_t source_rgb, destination_rgb, source_alpha, destination_alpha;
};

struct piano_render_pipeline_desc {
    struct piano_render_shader vertex, fragment;
    uint32_t color_formats[8], depth_format, samples; /* MTLPixelFormat, 0 disables an attachment. */
    struct piano_render_vertex_attribute attributes[31];
    struct piano_render_vertex_layout layouts[31];
    struct piano_render_blend blend[8];
    uint16_t sample_mask;
    uint8_t alpha_to_coverage, alpha_to_one;
};

struct piano_render_view {
    piano_render_buffer* buffer;
    uint64_t offset, length; /* 0 length selects the remainder of the allocation. */
};

struct piano_render_surface {
    struct piano_render_view memory;
    uint64_t layer_stride;
    uint32_t row_pitch;
    uint8_t tiled;
    struct piano_render_view flags; /* Optional UBWC flag plane for SYSMEM color/depth. */
    uint64_t flag_layer_stride;
    uint32_t flag_row_pitch;
};

struct piano_render_attachment {
    uint32_t format, load, store; /* MTLPixelFormat, MTLLoadAction, MTLStoreAction (0..3). */
    struct piano_render_surface backing, resolve;
    uint32_t clear[4]; /* Native RB_RESOLVE_CLEAR_COLOR RGBA words. */
    uint8_t clear_mask; /* Zero means all channels. Packed D24S8 uses aspect bits 1 and 2. */
};

struct piano_render_pass_desc {
    uint32_t width, height, layers, samples, mode;
    uint8_t latency_sensitive, prefer_gmem, has_render_area;
    uint32_t x, y, area_width, area_height;
    struct piano_render_attachment colors[8], depth, stencil;
};

struct piano_render_texture_desc {
    struct piano_render_view memory;
    uint32_t format, width, height, levels, layers, samples; /* Metal pixel format. */
    uint32_t mode; /* 0 linear, 1 tiled, 2 UBWC. */
    uint32_t row_pitch; /* Nonzero only for a linear IOSurface plane; see plane_offset. */
    uint64_t plane_offset;
    uint32_t base_mip, base_layer, mip_count, layer_count; /* Zero count selects all remaining. */
    uint32_t format_word; /* Translator's runtime texel-format word, when applicable. */
    uint32_t type, depth; /* tex::TextureType + 1. Zero retains the original 2D/array default. */
};

struct piano_render_texel_buffer_desc {
    struct piano_render_view memory;
    uint32_t format, element_count, structure_texels, format_word;
    uint64_t offset;
};

struct piano_render_sampler_desc {
    uint32_t min_filter, mag_filter, mip_filter; /* 0 nearest (mip none), 1 linear (mip nearest), mip 2 linear. */
    uint32_t s, t, r; /* 0 repeat, 1 clamp-to-edge, 2 mirrored repeat, 3 clamp-to-border. */
    uint32_t max_anisotropy, depth_compare;
    float min_lod, max_lod, lod_bias;
    uint32_t runtime_word;
    uint8_t normalized_coordinates;
};

struct piano_render_stencil {
    uint8_t compare, stencil_fail, depth_fail, depth_pass, read_mask, write_mask;
};

struct piano_render_depth_stencil {
    uint8_t depth_write, depth_compare, has_front, has_back;
    struct piano_render_stencil front, back;
};

struct piano_render_rasterizer {
    uint8_t cull_mode, winding, triangle_fill_mode, depth_clip_mode;
    float depth_bias, slope_scale, clamp;
};

struct piano_render_draw_desc {
    uint32_t primitive, index_type; /* MTLPrimitiveType, piano_render_index_type. */
    uint32_t count, instances, base_vertex, base_instance, first_index;
    uint32_t max_index; /* Largest index (indirect indexed: includes vertex offset). */
    uint32_t args_offset;
    uint8_t primitive_restart, provoking_vertex_last;
    struct piano_render_view indices, indirect;
};

struct piano_render_present_desc {
    struct piano_render_view source;
    uint32_t pixel_format, width, height, plane_count, layout; /* IOSurface fourcc and present::Layout. */
    uint64_t offset, row_pitch, length;
    uint32_t scanout_width, scanout_height;
    uint64_t scanout_row_pitch, scanout_length;
    uint8_t half_encoded, dpu_reachable, lossless_plane0, fetch_opaque, lease_acquired, generation_verified;
    /* Called after retirement. Action 0 is a DPU flip, 1 opaque BGRA copy,
       and 2 RGBA16F conversion. Nonzero callback result fails the swap. */
    int (*swap)(void*, uint32_t action, uint64_t fence,
                uint64_t source_iova, uint32_t source_stride, uint32_t dest_stride,
                uint32_t groups_x, uint32_t groups_y, uint32_t threads_x, uint32_t threads_y);
    void* context;
};

/* A frontend can share its open PianoA830 transport. When retain/release
   are NULL, the frontend keeps context alive until all render handles die. */
struct piano_render_transport {
    void* context;
    int32_t (*call)(void*, uint32_t method, const void*, size_t, void*, size_t*);
    int32_t (*map_cpu)(void*, uint32_t token, uint8_t coherent, uintptr_t*, size_t*);
    int32_t (*unmap_cpu)(void*, uint32_t token, uintptr_t);
    void (*retain)(void*);
    void (*release)(void*);
};

int piano_render_enabled(void);
const char* piano_render_last_error(void); /* This thread's diagnostic, valid until its next API call. */
void piano_render_pipeline_defaults(struct piano_render_pipeline_desc*);
void piano_render_pass_defaults(struct piano_render_pass_desc*);
int piano_render_engine_create(uint32_t connection, uint64_t iova_base, uint64_t iova_bytes,
                               piano_render_engine** out);
int piano_render_engine_create_with_transport(const struct piano_render_transport*,
                                              uint64_t iova_base, uint64_t iova_bytes,
                                              piano_render_engine** out);
void piano_render_engine_destroy(piano_render_engine*);
int piano_render_buffer_allocate(piano_render_engine*, size_t bytes, piano_render_buffer** out);
int piano_render_buffer_import(piano_render_engine*, void* pages, size_t bytes, uint8_t read_only,
                               uint64_t cpu_tag, void* owner, void (*retain)(void*),
                               void (*release)(void*), piano_render_buffer** out);
void* piano_render_buffer_contents(piano_render_buffer*);
void piano_render_buffer_destroy(piano_render_buffer*);
int piano_render_pipeline_create(piano_render_engine*, const struct piano_render_pipeline_desc*,
                                 piano_render_pipeline** out);
void piano_render_pipeline_destroy(piano_render_pipeline*);
int piano_render_begin(const struct piano_render_pass_desc*, piano_render_encoder** out);
void piano_render_encoder_destroy(piano_render_encoder*);
int piano_render_set_pipeline(piano_render_encoder*, const piano_render_pipeline*);
int piano_render_set_buffer(piano_render_encoder*, uint32_t stage, uint32_t slot,
                            struct piano_render_view);
int piano_render_set_texture(piano_render_encoder*, uint32_t stage, uint32_t slot,
                             const struct piano_render_texture_desc*); /* NULL unbinds. */
int piano_render_set_texel_buffer(piano_render_encoder*, uint32_t stage, uint32_t slot,
                                  const struct piano_render_texel_buffer_desc*); /* NULL unbinds. */
int piano_render_set_sampler(piano_render_encoder*, uint32_t stage, uint32_t slot,
                             const struct piano_render_sampler_desc*); /* NULL unbinds. */
int piano_render_set_viewport(piano_render_encoder*, double x, double y, double width, double height,
                              double znear, double zfar);
int piano_render_set_scissor(piano_render_encoder*, int32_t x, int32_t y, int32_t width, int32_t height);
int piano_render_set_stencil_reference(piano_render_encoder*, uint8_t front, uint8_t back);
int piano_render_set_blend_color(piano_render_encoder*, float red, float green, float blue, float alpha);
int piano_render_set_depth_stencil(piano_render_encoder*, const struct piano_render_depth_stencil*);
int piano_render_set_rasterizer(piano_render_encoder*, const struct piano_render_rasterizer*);
int piano_render_draw(piano_render_encoder*, const struct piano_render_draw_desc*);
int piano_render_end(piano_render_engine*, const piano_render_encoder*, piano_render_commands** out);
void piano_render_commands_destroy(piano_render_commands*);
int piano_render_submit(piano_render_engine*, const piano_render_commands*,
                        const struct piano_render_present_desc*, uint64_t* fence);

#ifdef __cplusplus
}
#endif
