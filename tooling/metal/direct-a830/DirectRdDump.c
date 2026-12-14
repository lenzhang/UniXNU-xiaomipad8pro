/*
 * Copyright © 2012 Rob Clark <robclark@freedesktop.org> — privacy-scan: ok (published Mesa copyright attribution)
 * Copyright © 2024 Igalia S.L.
 * SPDX-License-Identifier: MIT
 *
 * Adapted from Mesa (Droid-VM/mesa cecc0e96d7193c72356a31abb0cc589e4fc0415e):
 *   src/freedreno/common/redump.h
 *   src/freedreno/common/freedreno_rd_output.c
 */
#include "DirectRdDump.h"

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

enum { PIANO_DIRECT_RD_DEFAULT_MAX_MB = 512 };

static const char *rd_dir_path;
static uint64_t rd_max_bytes = (uint64_t)PIANO_DIRECT_RD_DEFAULT_MAX_MB << 20;
static pthread_once_t rd_env_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t rd_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint64_t rd_total_bytes;
static uint32_t rd_submit_seq;
static bool rd_capped;
static bool rd_dir_ready;

static uint64_t
parse_max_mb(const char *value)
{
   if (!value || !*value)
      return (uint64_t)PIANO_DIRECT_RD_DEFAULT_MAX_MB << 20;
   if (value[0] < '0' || value[0] > '9')
      return (uint64_t)PIANO_DIRECT_RD_DEFAULT_MAX_MB << 20;
   errno = 0;
   char *end = NULL;
   unsigned long long mb = strtoull(value, &end, 10);
   if (errno != 0 || !end || *end != '\0' || mb > (UINT64_MAX >> 20))
      return (uint64_t)PIANO_DIRECT_RD_DEFAULT_MAX_MB << 20;
   return (uint64_t)mb << 20;
}

static void
rd_env_init_once(void)
{
   const char *dir = getenv("PIANO_DIRECT_RD_DUMP");
   if (dir && *dir) {
      rd_dir_path = dir;
      rd_max_bytes = parse_max_mb(getenv("PIANO_DIRECT_RD_DUMP_MAX_MB"));
   }
}

bool
piano_direct_rd_enabled(void)
{
   pthread_once(&rd_env_once, rd_env_init_once);
   return rd_dir_path != NULL;
}

static bool
ensure_directory(const char *path)
{
   if (!path || !*path)
      return false;
   char buf[PATH_MAX];
   const size_t len = strlen(path);
   if (len >= sizeof(buf))
      return false;
   memcpy(buf, path, len + 1);
   for (char *p = buf + 1; *p; ++p) {
      if (*p == '/') {
         *p = '\0';
         if (mkdir(buf, 0755) != 0 && errno != EEXIST)
            return false;
         *p = '/';
      }
   }
   return mkdir(buf, 0755) == 0 || errno == EEXIST;
}

struct piano_rd_stream {
   gzFile file;
   uint64_t budget;
   bool capped;
   bool failed;
};

static bool
rd_stream_write(struct piano_rd_stream *out, const void *buffer, size_t size)
{
   if (out->capped || out->failed)
      return false;
   const uint8_t *pos = (const uint8_t *)buffer;
   while (size > 0) {
      const unsigned chunk = size > (1u << 20) ? (1u << 20) : (unsigned)size;
      const int ret = gzwrite(out->file, pos, chunk);
      if (ret <= 0) {
         out->failed = true;
         return false;
      }
      pos += ret;
      size -= (size_t)ret;
      const z_off_t disk = gzoffset(out->file);
      if (disk < 0) {
         out->failed = true;
         return false;
      }
      if ((uint64_t)disk > out->budget) {
         out->capped = true;
         return false;
      }
   }
   return true;
}

static bool
rd_stream_write_section(struct piano_rd_stream *out, enum rd_sect_type type,
                        const void *buffer, uint32_t size)
{
   if (size > (uint32_t)INT32_MAX) {
      out->failed = true;
      return false;
   }
   const uint32_t hdr[2] = { (uint32_t)type, size };
   if (!rd_stream_write(out, hdr, sizeof(hdr)))
      return false;
   if (size > 0 && !rd_stream_write(out, buffer, size))
      return false;
   return true;
}

bool
piano_direct_rd_dump_submit(uint64_t chip_id,
                            const char *cmd_name,
                            const char *marker,
                            const struct piano_rd_buffer *buffers,
                            size_t buffer_count,
                            const struct piano_rd_cmdstream *cmdstreams,
                            size_t cmdstream_count)
{
   if (!piano_direct_rd_enabled())
      return false;

   pthread_mutex_lock(&rd_mutex);
   if (rd_capped) {
      pthread_mutex_unlock(&rd_mutex);
      return false;
   }
   if (rd_total_bytes >= rd_max_bytes) {
      rd_capped = true;
      fprintf(stderr, "direct-rd-dump: reached %" PRIu64 " MiB cap after %u submit(s)\n",
              rd_max_bytes >> 20, rd_submit_seq);
      pthread_mutex_unlock(&rd_mutex);
      return false;
   }
   if (!rd_dir_ready) {
      if (!ensure_directory(rd_dir_path)) {
         pthread_mutex_unlock(&rd_mutex);
         return false;
      }
      rd_dir_ready = true;
   }

   const long pid = (long)getpid();
   const uint32_t seq = rd_submit_seq;
   char final_path[PATH_MAX], tmp_path[PATH_MAX];
   if (snprintf(final_path, sizeof(final_path), "%s/%ld-%05u.rd", rd_dir_path, pid, seq) >= (int)sizeof(final_path) ||
       snprintf(tmp_path, sizeof(tmp_path), "%s/.%ld-%05u.rd.tmp", rd_dir_path, pid, seq) >= (int)sizeof(tmp_path)) {
      pthread_mutex_unlock(&rd_mutex);
      return false;
   }

   struct piano_rd_stream out = {
      .file = gzopen(tmp_path, "wb"),
      .budget = rd_max_bytes - rd_total_bytes,
   };
   if (!out.file) {
      pthread_mutex_unlock(&rd_mutex);
      return false;
   }

   rd_stream_write_section(&out, RD_CHIP_ID, &chip_id, sizeof(chip_id));
   const char *cmd = (cmd_name && *cmd_name) ? cmd_name : "piano-direct";
   rd_stream_write_section(&out, RD_CMD, cmd, (uint32_t)(strlen(cmd) + 1));
   if (marker && *marker)
      rd_stream_write_section(&out, RD_TEST, marker, (uint32_t)(strlen(marker) + 1));

   for (size_t i = 0; i < buffer_count && !out.capped && !out.failed; ++i) {
      const struct piano_rd_buffer *b = &buffers[i];
      if (!b->bytes || b->bytes > (uint64_t)INT32_MAX)
         continue;
      const uint32_t addr[3] = {
         (uint32_t)b->iova,
         (uint32_t)b->bytes,
         (uint32_t)(b->iova >> 32),
      };
      if (!rd_stream_write_section(&out, RD_GPUADDR, addr, sizeof(addr)))
         break;
      if (b->data)
         rd_stream_write_section(&out, RD_BUFFER_CONTENTS, b->data, (uint32_t)b->bytes);
   }

   for (size_t i = 0; i < cmdstream_count && !out.capped && !out.failed; ++i) {
      const struct piano_rd_cmdstream *cs = &cmdstreams[i];
      if (!cs->dwords)
         continue;
      const uint32_t addr[3] = {
         (uint32_t)cs->iova,
         cs->dwords,
         (uint32_t)(cs->iova >> 32),
      };
      rd_stream_write_section(&out, RD_CMDSTREAM_ADDR, addr, sizeof(addr));
   }

   const int close_ret = gzclose(out.file);
   if (close_ret != Z_OK)
      out.failed = true;

   bool committed = false;
   if (!out.capped && !out.failed) {
      struct stat st;
      if (stat(tmp_path, &st) == 0 && st.st_size >= 0) {
         const uint64_t file_bytes = (uint64_t)st.st_size;
         if (file_bytes <= out.budget) {
            if (rename(tmp_path, final_path) == 0) {
               rd_total_bytes += file_bytes;
               ++rd_submit_seq;
               committed = true;
               if (rd_total_bytes >= rd_max_bytes) {
                  rd_capped = true;
                  fprintf(stderr, "direct-rd-dump: reached %" PRIu64 " MiB cap after %u submit(s)\n",
                          rd_max_bytes >> 20, rd_submit_seq);
               }
            }
         } else {
            out.capped = true;
         }
      }
   }

   if (!committed) {
      unlink(tmp_path);
      if (out.capped) {
         rd_capped = true;
         fprintf(stderr, "direct-rd-dump: reached %" PRIu64 " MiB cap after %u submit(s)\n",
                 rd_max_bytes >> 20, rd_submit_seq);
      }
   }

   pthread_mutex_unlock(&rd_mutex);
   return committed;
}
