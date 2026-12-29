/* SPDX-License-Identifier: MIT */
/* The Direct target compiler runs in Metal's compiler service, never in the client. This is what both sides share:
 * the version of their messages, the options a compile takes from its client, and the way a request travels. */
#pragma once

#include "../compiler.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The messages of DirectTargetCodec.hpp. Beside it every message carries PIANO_DIRECT_BUILD_TAG, so that a client
 * and a plugin of two builds never read each other's binding or machine code. */
enum { PIANO_TARGET_MAGIC = 0x54445031 /* "1PDT" */, PIANO_TARGET_VERSION = 1 };

/* One compiled variant of a PIANO_DIRECT_DUMP_ISA run: the text of its files and its index row. */
struct piano_target_capture {
   uint64_t key;
   bool replaces; /* the same kernel with its loops kept takes the unrolled one's place */
   const char *isa;
   size_t isa_bytes;
   const char *stats;
   size_t stats_bytes;
   const char *row;
   size_t row_bytes;
};

/* What a compile on this thread uses instead of the process's environment: the service has its client's choices, not
 * its own, and hands a captured variant back instead of writing files its sandbox refuses. */
struct piano_target_scope {
   bool pack_tile_payload, fold_tile_exports, mps_gemm, dump_isa;
   void (*capture)(void *context, const struct piano_target_capture *variant);
   void *context;
};
/* Returns the scope it replaces; NULL is the process's own environment. */
const struct piano_target_scope *piano_target_enter(const struct piano_target_scope *scope);
/* Writes the variant's files, or gives it to the scope's receiver. */
void piano_target_captured(const struct piano_target_capture *variant);

bool piano_direct_dump_isa_enabled(void);
const char *piano_direct_set_compile_label(const char *label);
const char *piano_direct_compile_label(void);
uint64_t piano_direct_variant_hash(uint32_t chip_id, const uint32_t *words, size_t count, const char *entry,
                                   const char *metal_entry, const struct piano_direct_air_abi *abi,
                                   uint32_t allowed_isam, enum piano_grid_part part, const uint16_t local[3]);

/* Carries one request to the compiler and its reply back, on the calling thread. `receive` is called once with a reply
 * that is valid during the call. Returns false with the reason in `error` when no reply came. */
typedef void (*piano_target_receiver)(void *context, const void *reply, size_t bytes);
typedef bool (*piano_target_transport)(void *context, const void *request, size_t bytes,
                                       piano_target_receiver receive, void *receiver, char *error, size_t capacity);
/* The process's one way to the compiler. Later calls replace an earlier one. */
void piano_target_connect(piano_target_transport transport, void *context);

/* The GPU that programs are for. A translation then brings the machine code its pipeline starts with. */
void piano_target_device(uint32_t chip_id, uint64_t uche_trap);

/* The service's identity for the framework's cache: PIANO_DIRECT_BUILD_TAG as 32 bytes. */
void piano_target_identity(uint8_t identity[32]);

/* The metallib of piano_direct_compiler, the function every request travels with. Never freed. */
const void *piano_target_carrier(size_t *bytes);

#ifdef __cplusplus
}
#endif
