/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct nir_shader;
struct ir3_driver_ubo;
struct piano_direct_air_abi;

#ifdef __cplusplus
extern "C" {
#endif

/* RootTable has 32-byte entries. Metal buffer slots start after null and sink. */
enum { PIANO_ROOT_ENTRY_BYTES = 32, PIANO_ROOT_FIRST_SLOT = 2 };
enum { PIANO_RT_BLAS = 1, PIANO_RT_TLAS = 2 };

bool tu_nir_lower_ray_queries(struct nir_shader *nir);
bool piano_direct_lower_ray_queries(struct nir_shader *nir,
                                    const struct piano_direct_air_abi *abi,
                                    struct ir3_driver_ubo *arguments,
                                    uint32_t *blas_slots, uint32_t *tlas_slots,
                                    const char **error);

#ifdef __cplusplus
}
#endif
