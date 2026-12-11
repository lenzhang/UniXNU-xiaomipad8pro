/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { PIANO_DIRECT_BINDINGS = 31, PIANO_DIRECT_ARGUMENT_UBO = 1 };

struct piano_direct_spec {
   uint32_t id;
   uint32_t value;
};

struct piano_direct_rt_slot {
   uint32_t set;
   uint32_t binding;
   uint32_t slot;
   uint32_t kind;
};

struct piano_direct_air_abi {
   uint32_t bindings;
   uint32_t writes;
   uint32_t root_offset; /* UINT32_MAX if unused */
   const struct piano_direct_spec *specs;
   size_t spec_count;
   const struct piano_direct_rt_slot *rt_slots;
   size_t rt_count;
};

struct piano_direct_shader {
   void *binary;
   uint32_t binary_bytes;
   uint32_t instruction_units;
   uint32_t instruction_cache_units;
   uint32_t subgroup_size;
   uint16_t local[3];
   uint32_t bindings;
   uint32_t writes;
   uint32_t constlen;
   uint32_t constant_data_offset;
   uint32_t constant_data_bytes;
   uint32_t argument_dwords;
   int32_t constant_ubo;
   int32_t driver_ubo;
   uint32_t driver_dwords;
   uint32_t shared_bytes;
   uint32_t branchstack;
   uint32_t full_regs;
   uint32_t half_regs;
   uint32_t workgroup_id;
   uint32_t local_id;
   uint8_t double_threadsize;
   uint8_t supports_double_threadsize;
   uint8_t merged_regs;
   uint8_t early_preamble;
   uint8_t round_robin;
   uint8_t linear_dispatch;
   uint8_t physical_spirv;
   uint8_t uses_root_table;
   uint8_t uses_ray_intersection;
   uint32_t blas_slots;
   uint32_t tlas_slots;
};

struct piano_direct_driver_params {
   uint32_t words[16];
};

int piano_direct_compile(uint32_t chip_id, uint64_t uche_trap,
                         const uint32_t *words, size_t count, const char *entry,
                         struct piano_direct_shader *out, const char **error);
int piano_direct_compile_air_spirv(uint32_t chip_id, uint64_t uche_trap,
                                  const uint32_t *words, size_t count, const char *entry,
                                  const struct piano_direct_air_abi *abi,
                                  struct piano_direct_shader *out, const char **error);
typedef int (*piano_direct_air_consumer)(void *context, const uint32_t *words,
                                        size_t count, const char *entry,
                                        uint32_t bindings, uint32_t writes, uint32_t root_offset,
                                        const struct piano_direct_spec *specs,
                                        size_t spec_count,
                                        const struct piano_direct_rt_slot *rt_slots,
                                        size_t rt_count);
int piano_direct_translate_air(const uint8_t *input, size_t bytes, const char *entry,
                               const uint32_t local[3], bool raytracing, piano_direct_air_consumer consume,
                               void *context, char *error, size_t capacity);
struct piano_direct_driver_params piano_direct_compute_params(const uint32_t groups[3],
                                                               uint32_t subgroup);

#ifdef __cplusplus
}
#endif
