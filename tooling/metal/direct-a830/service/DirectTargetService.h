/* SPDX-License-Identifier: MIT */
/* What the plugin uses of the compiler beyond compiler.h: the translator's graphics entry points
 * (render/GraphicsSpecialization.rs) and the packed form of a graphics pipeline's machine code. */
#pragma once

#include "DirectTarget.h"
#include "../gfx/DirectGraphicsCompiler.h"

#ifdef __cplusplus
extern "C" {
#endif

int piano_render_translate_air(const uint8_t *vs, size_t vs_bytes, const uint8_t *fs, size_t fs_bytes,
                               const char *vertex, const char *fragment, const struct gfx_air_options *options,
                               gfx_air_consumer consume, void *context, char *error, size_t capacity);
bool piano_render_gfx_specialize(const struct piano_direct_function_constant *vertex, size_t vertex_count,
                                 const struct piano_direct_function_constant *fragment, size_t fragment_count,
                                 const struct piano_direct_linked_function *vertex_links, size_t vertex_link_count,
                                 const struct piano_direct_linked_function *fragment_links, size_t fragment_link_count);
void piano_render_gfx_clear_specialization(void);

/* Compiles linked stages (gfx_compile_native) and packs the result as render/DirectRenderCompiler.c restores it. */
bool piano_target_pack_native(const struct gfx_air_stage *const *air, const struct gfx_texture_classes classes[2],
                              piano_target_receiver receive, void *receiver, const char **error);

#ifdef __cplusplus
}
#endif
