/* SPDX-License-Identifier: MIT */
/* The entry points of the compiler that cannot keep their name in the driver, where the translator's archive has the
 * same one: meson.build maps each caller to these. DirectTargetClient.cpp sends their work to Metal's service. */
#pragma once

#include "DirectTarget.h"
#include "../gfx/DirectGraphicsCompiler.h"

#ifdef __cplusplus
extern "C" {
#endif

int piano_target_linked_air_info(const uint8_t *input, size_t bytes, const char *entry, bool raytracing,
                                 const struct piano_direct_function_constant *constants, size_t constant_count,
                                 const struct piano_direct_linked_function *linked, size_t linked_count,
                                 uint32_t max_threads, struct piano_direct_compute_caps caps,
                                 struct piano_direct_compute_info *info, char *error, size_t capacity);
int piano_target_translate_linked_air(const uint8_t *input, size_t bytes, const char *entry,
                                      const uint32_t local[3], bool raytracing,
                                      const struct piano_direct_function_constant *constants, size_t constant_count,
                                      const struct piano_direct_linked_function *linked, size_t linked_count,
                                      struct piano_direct_compute_caps caps, piano_direct_air_consumer consume,
                                      void *context, char *error, size_t capacity);
bool piano_target_specialize(const struct piano_direct_function_constant *vertex, size_t vertex_count,
                             const struct piano_direct_function_constant *fragment, size_t fragment_count,
                             const struct piano_direct_linked_function *vertex_links, size_t vertex_link_count,
                             const struct piano_direct_linked_function *fragment_links, size_t fragment_link_count);
void piano_target_clear_specialization(void);
int piano_target_translate_render(const uint8_t *vs, size_t vs_bytes, const uint8_t *fs, size_t fs_bytes,
                                  const char *vertex, const char *fragment, const struct gfx_air_options *options,
                                  gfx_air_consumer consume, void *context, char *error, size_t capacity);
/* The machine code of linked stages, in the form DirectRenderCompiler.c restores. */
bool piano_target_render_native(const struct gfx_air_stage *const *air, const struct gfx_texture_classes classes[2],
                                piano_target_receiver receive, void *receiver, const char **error);

#ifdef __cplusplus
}
#endif
