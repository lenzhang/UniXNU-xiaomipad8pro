/* SPDX-License-Identifier: MIT */
/* The part of the Direct target compiler that its clients need as well: the options, the capture files, the name of a
 * variant, and the facts of the device. No lowering. Moved out of compiler.c, which now runs in Metal's service. */
#include "DirectTarget.h"
#include "../DirectRdDump.h"
#include "DirectBuildTag.h"

#include "adreno_common.xml.h"
#include "freedreno_dev_info.h"
#include "ir3/ir3_compiler.h"
#include "ir3/ir3_shader.h"

#include <CommonCrypto/CommonDigest.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

static bool pack_payload, fold_tile_exports, mps_gemm = true;
static pthread_once_t tile_options_once = PTHREAD_ONCE_INIT;

static char dump_isa_dir_path[PATH_MAX];
static pthread_once_t dump_isa_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t dump_isa_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint64_t *dumped_isa_keys;
static size_t dumped_isa_count, dumped_isa_cap;
static uint32_t dumped_isa_tmp_seq;
static _Thread_local const char *compile_label_tls;
static _Thread_local const struct piano_target_scope *scope_tls;

static void
read_dump_isa_env(void)
{
   piano_capture_path(dump_isa_dir_path, getenv("PIANO_DIRECT_DUMP_ISA"));
}

static const char *
dump_isa_dir(void)
{
   pthread_once(&dump_isa_once, read_dump_isa_env);
   return dump_isa_dir_path[0] ? dump_isa_dir_path : NULL;
}

bool
piano_direct_dump_isa_enabled(void)
{
   return scope_tls ? scope_tls->dump_isa : dump_isa_dir() != NULL;
}

const char *
piano_direct_set_compile_label(const char *label)
{
   const char *prev = compile_label_tls;
   compile_label_tls = label;
   return prev;
}

const char *
piano_direct_compile_label(void)
{
   return compile_label_tls;
}

const struct piano_target_scope *
piano_target_enter(const struct piano_target_scope *scope)
{
   const struct piano_target_scope *prev = scope_tls;
   scope_tls = scope;
   return prev;
}

static void
sha256_update_bytes(CC_SHA256_CTX *ctx, const void *data, size_t bytes)
{
   const uint8_t *p = data;
   while (bytes) {
      const size_t chunk = bytes > (1u << 30) ? (1u << 30) : bytes;
      CC_SHA256_Update(ctx, p, (CC_LONG)chunk);
      p += chunk;
      bytes -= chunk;
   }
}

static void
sha256_update_u32(CC_SHA256_CTX *ctx, uint32_t v)
{
   uint8_t le[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
   CC_SHA256_Update(ctx, le, sizeof(le));
}

static void
sha256_update_u64(CC_SHA256_CTX *ctx, uint64_t v)
{
   sha256_update_u32(ctx, (uint32_t)v);
   sha256_update_u32(ctx, (uint32_t)(v >> 32));
}

/* Shared by compiler.c (PIANO_DIRECT_DUMP_ISA) and engine.cpp (GPU timing and
 * RD submit markers) so all three captures join on the exact same 64-bit key. */
uint64_t
piano_direct_variant_hash(uint32_t chip_id,
                          const uint32_t *words, size_t count,
                          const char *entry, const char *metal_entry,
                          const struct piano_direct_air_abi *abi,
                          uint32_t allowed_isam,
                          enum piano_grid_part part,
                          const uint16_t local[3])
{
   static const char domain[] = "PIANO_DIRECT_VARIANT_V1";
   CC_SHA256_CTX ctx;
   CC_SHA256_Init(&ctx);
   CC_SHA256_Update(&ctx, domain, sizeof(domain));
   sha256_update_u32(&ctx, chip_id);
   sha256_update_u32(&ctx, (uint32_t)part);
   sha256_update_u32(&ctx, allowed_isam);
   sha256_update_u32(&ctx, local ? local[0] : 0u);
   sha256_update_u32(&ctx, local ? local[1] : 0u);
   sha256_update_u32(&ctx, local ? local[2] : 0u);
   const size_t entry_len = entry ? strlen(entry) : 0;
   sha256_update_u64(&ctx, entry_len);
   if (entry_len)
      sha256_update_bytes(&ctx, entry, entry_len);
   sha256_update_u64(&ctx, count);
   if (words && count)
      sha256_update_bytes(&ctx, words, count * sizeof(uint32_t));
   sha256_update_u32(&ctx, abi ? 1u : 0u);
   if (abi) {
      sha256_update_u32(&ctx, abi->bindings);
      sha256_update_u32(&ctx, abi->writes);
      sha256_update_u32(&ctx, abi->root_offset);
      sha256_update_u32(&ctx, abi->region_offset);
      sha256_update_u32(&ctx, abi->threadgroup_mask);
      sha256_update_u32(&ctx, abi->static_threadgroup_bytes);
      sha256_update_u32(&ctx, abi->blob_binding);
      sha256_update_u64(&ctx, abi->blob_bytes);
      if (abi->blob && abi->blob_bytes)
         sha256_update_bytes(&ctx, abi->blob, abi->blob_bytes);
      sha256_update_u64(&ctx, abi->spec_count);
      for (size_t i = 0; i < abi->spec_count; ++i) {
         sha256_update_u32(&ctx, abi->specs[i].id);
         sha256_update_u32(&ctx, abi->specs[i].value);
         sha256_update_u32(&ctx, abi->specs[i].kind);
         sha256_update_u32(&ctx, abi->specs[i].index);
         sha256_update_u32(&ctx, abi->specs[i].mask);
      }
      sha256_update_u64(&ctx, abi->descriptor_count);
      for (size_t i = 0; i < abi->descriptor_count; ++i) {
         sha256_update_u32(&ctx, abi->descriptors[i].binding);
         sha256_update_u32(&ctx, abi->descriptors[i].heap_index);
         sha256_update_u32(&ctx, abi->descriptors[i].flags);
         sha256_update_u32(&ctx, abi->descriptors[i].texture_slot);
         sha256_update_u32(&ctx, abi->descriptors[i].sample_type);
         sha256_update_u32(&ctx, abi->descriptors[i].sampler_slot);
         sha256_update_u32(&ctx, abi->descriptors[i].sampler_state);
      }
      sha256_update_u64(&ctx, abi->push_word_count);
      for (size_t i = 0; i < abi->push_word_count; ++i) {
         sha256_update_u32(&ctx, abi->push_words[i].offset);
         sha256_update_u32(&ctx, abi->push_words[i].kind);
         sha256_update_u32(&ctx, abi->push_words[i].index);
         sha256_update_u32(&ctx, abi->push_words[i].mask);
      }
      sha256_update_u64(&ctx, abi->rt_count);
      for (size_t i = 0; i < abi->rt_count; ++i) {
         sha256_update_u32(&ctx, abi->rt_slots[i].set);
         sha256_update_u32(&ctx, abi->rt_slots[i].binding);
         sha256_update_u32(&ctx, abi->rt_slots[i].slot);
         sha256_update_u32(&ctx, abi->rt_slots[i].kind);
      }
      for (unsigned i = 0; i < PIANO_DIRECT_BINDINGS; ++i)
         sha256_update_u32(&ctx, abi->storage_bindings[i]);
   }
   /* Give the GEMM path its own capture key for the same translated source. */
   if (abi && piano_direct_mps_gemm_entry(metal_entry) && piano_direct_mps_gemm_enabled()) {
      const size_t metal_entry_len = strlen(metal_entry);
      sha256_update_u64(&ctx, metal_entry_len);
      sha256_update_bytes(&ctx, metal_entry, metal_entry_len);
   }
   uint8_t digest[CC_SHA256_DIGEST_LENGTH];
   CC_SHA256_Final(digest, &ctx);
   uint64_t key = 0;
   for (size_t i = 0; i < sizeof(key); ++i)
      key = (key << 8) | digest[i];
   return key;
}

static bool
write_file_atomic(int dir, const char *filename, uint32_t seq,
                  const char *data, size_t bytes)
{
   char tmp_path[80];
   snprintf(tmp_path, sizeof(tmp_path), ".%s.tmp.%ld.%u", filename, (long)getpid(), seq);
   const int fd = openat(dir, tmp_path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
   if (fd < 0)
      return false;
   size_t off = 0;
   bool ok = true;
   while (off < bytes) {
      const ssize_t w = write(fd, data + off, bytes - off);
      if (w < 0) {
         if (errno == EINTR)
            continue;
         ok = false;
         break;
      }
      if (w == 0) {
         ok = false;
         break;
      }
      off += (size_t)w;
   }
   if (close(fd) != 0)
      ok = false;
   if (!ok || renameat(dir, tmp_path, dir, filename) != 0) {
      unlinkat(dir, tmp_path, 0);
      return false;
   }
   return true;
}

static bool
append_index_row(int dir, const char *row, size_t row_len)
{
   static const char header[] =
      "key\tlabel\tlocal\tinstrs\tnops\tss\tsy\tsstall\tsystall\tfull_regs\thalf_regs\t"
      "max_waves\tconstlen\tbranchstack\tshared_bytes\tpvtmem_bytes\tinstrlen\tsizedwords\t"
      "subgroup_size\tdouble_threadsize\tpreamble_instrs\tearly_preamble\tlinear_dispatch\t"
      "part\tallowed_isam\tisam_bindings\tpasses\n";
   const int fd = openat(dir, "index.tsv", O_WRONLY | O_CREAT | O_APPEND |
                         O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
   if (fd < 0)
      return false;
   struct stat st;
   bool ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_nlink == 1 &&
             flock(fd, LOCK_EX) == 0 && fstat(fd, &st) == 0 && st.st_nlink == 1;
   if (ok && st.st_size == 0) {
      size_t off = 0;
      const size_t hlen = sizeof(header) - 1;
      while (off < hlen) {
         const ssize_t w = write(fd, header + off, hlen - off);
         if (w < 0 && errno == EINTR)
            continue;
         if (w <= 0) {
            ok = false;
            break;
         }
         off += (size_t)w;
      }
   }
   size_t off = 0;
   while (ok && off < row_len) {
      const ssize_t w = write(fd, row + off, row_len - off);
      if (w < 0 && errno == EINTR)
         continue;
      if (w <= 0) {
         ok = false;
         break;
      }
      off += (size_t)w;
   }
   return close(fd) == 0 && ok;
}

static void
write_captured(const char *dir, const struct piano_target_capture *variant)
{
   char key_hex[17];
   snprintf(key_hex, sizeof(key_hex), "%016" PRIx64, variant->key);
   pthread_mutex_lock(&dump_isa_mutex);
   bool seen = false;
   /* Code with its loops kept takes the place of the same kernel's with them unrolled. */
   for (size_t i = 0; i < dumped_isa_count && !variant->replaces; ++i) {
      if (dumped_isa_keys[i] == variant->key) {
         seen = true;
         break;
      }
   }
   const int dir_fd = seen ? -1 : piano_capture_open_dir(dir);
   if (dir_fd >= 0) {
      char isa_name[32], stats_name[32];
      snprintf(isa_name, sizeof(isa_name), "%s.isa", key_hex);
      snprintf(stats_name, sizeof(stats_name), "%s.stats", key_hex);
      const uint32_t seq = ++dumped_isa_tmp_seq;
      const bool complete =
         write_file_atomic(dir_fd, isa_name, seq, variant->isa, variant->isa_bytes) &&
         write_file_atomic(dir_fd, stats_name, seq, variant->stats, variant->stats_bytes) &&
         append_index_row(dir_fd, variant->row, variant->row_bytes);
      close(dir_fd);
      if (!complete)
         goto unlock;
      if (dumped_isa_count == dumped_isa_cap) {
         const size_t next_cap = dumped_isa_cap ? dumped_isa_cap * 2 : 64;
         uint64_t *grown = realloc(dumped_isa_keys, next_cap * sizeof(*grown));
         if (grown) {
            dumped_isa_keys = grown;
            dumped_isa_cap = next_cap;
         }
      }
      if (dumped_isa_count < dumped_isa_cap)
         dumped_isa_keys[dumped_isa_count++] = variant->key;
   }
unlock:
   pthread_mutex_unlock(&dump_isa_mutex);
}

void
piano_target_captured(const struct piano_target_capture *variant)
{
   if (scope_tls)
      scope_tls->capture(scope_tls->context, variant);
   else
      write_captured(dump_isa_dir_path, variant);
}

void
piano_target_identity(uint8_t identity[32])
{
   for (unsigned i = 0; i < 32; ++i) {
      const char byte[] = {PIANO_DIRECT_BUILD_TAG[2 * i], PIANO_DIRECT_BUILD_TAG[2 * i + 1], 0};
      identity[i] = (uint8_t)strtoul(byte, NULL, 16);
   }
}

static void
read_tile_options(void)
{
   const char *value = getenv("PIANO_DIRECT_PACK_TILE_PAYLOAD");
   pack_payload = value && !strcmp(value, "1");
   value = getenv("PIANO_DIRECT_FOLD_TILE_EXPORTS");
   fold_tile_exports = value && !strcmp(value, "1");
   /* The MPS GEMM replacement is on unless a run asks for the plain path. */
   value = getenv("PIANO_DIRECT_MPS_GEMM");
   mps_gemm = !(value && !strcmp(value, "0"));
}

bool
piano_direct_pack_tile_payload_enabled(void)
{
   if (scope_tls)
      return scope_tls->pack_tile_payload;
   pthread_once(&tile_options_once, read_tile_options);
   return pack_payload;
}

bool
piano_direct_fold_tile_exports_enabled(void)
{
   if (scope_tls)
      return scope_tls->fold_tile_exports;
   pthread_once(&tile_options_once, read_tile_options);
   return fold_tile_exports;
}

bool
piano_direct_mps_gemm_enabled(void)
{
   if (scope_tls)
      return scope_tls->mps_gemm;
   pthread_once(&tile_options_once, read_tile_options);
   return mps_gemm;
}

/* The two MetalPerformanceShaders FP32 matrix-multiply entry points. */
bool
piano_direct_mps_gemm_entry(const char *metal_entry)
{
   static const char *const names[] = {"NDArrayMatrixMultiplyNNA14", "NDArrayMatrixMultiplyNNA14_EdgeCase"};
   if (!metal_entry)
      return false;
   for (unsigned i = 0; i < ARRAY_SIZE(names); ++i)
      if (!strcmp(metal_entry, names[i]))
         return true;
   return false;
}

struct piano_direct_driver_params
piano_direct_compute_params(const uint32_t groups[3], uint32_t subgroup)
{
   const struct ir3_driver_params_cs params = {
      .num_work_groups_x = groups[0],
      .num_work_groups_y = groups[1],
      .num_work_groups_z = groups[2],
      .subgroup_size = subgroup,
      .subgroup_id_shift = util_logbase2(subgroup),
   };
   struct piano_direct_driver_params out;
   STATIC_ASSERT(sizeof(params) == sizeof(out));
   STATIC_ASSERT(IR3_DP_CS(num_work_groups_x) == 0 &&
                 IR3_DP_CS(num_work_groups_y) == 1 &&
                 IR3_DP_CS(num_work_groups_z) == 2);
   memcpy(out.words, &params, sizeof(params));
   return out;
}

struct piano_direct_compute_caps
piano_direct_compute_capabilities(uint32_t chip_id)
{
   const struct fd_dev_id id = { .chip_id = chip_id };
   const struct fd_dev_info info = fd_dev_info(&id);
   return (struct piano_direct_compute_caps) {
      .shared_bytes = info.cs_shared_mem_size,
      // The Direct compiler pins IR3_SINGLE_ONLY; use the actual wave width.
      .native_subgroup_size = info.chip >= A7XX ? info.threadsize_base : 0,
      .max_subgroups = info.max_waves,
   };
}
