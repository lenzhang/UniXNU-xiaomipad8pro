/*
 * Copyright © 2012 Rob Clark <robclark@freedesktop.org> — privacy-scan: ok (published Mesa copyright attribution)
 * Copyright © 2024 Igalia S.L.
 * SPDX-License-Identifier: MIT
 *
 * Adapted from Mesa (Droid-VM/mesa cecc0e96d7193c72356a31abb0cc589e4fc0415e):
 *   src/freedreno/common/redump.h
 *   src/freedreno/common/freedreno_rd_output.h
 */
#pragma once

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef REDUMP_H_
enum rd_sect_type {
   RD_NONE,
   RD_TEST,           /* ascii text */
   RD_CMD,            /* ascii text */
   RD_GPUADDR,        /* u32 gpuaddr, u32 size */
   RD_CONTEXT,        /* raw dump */
   RD_CMDSTREAM,      /* raw dump */
   RD_CMDSTREAM_ADDR, /* gpu addr of cmdstream */
   RD_PARAM,          /* u32 param_type, u32 param_val, u32 bitlen */
   RD_FLUSH,          /* empty, clear previous params */
   RD_PROGRAM,        /* shader program, raw dump */
   RD_VERT_SHADER,
   RD_FRAG_SHADER,
   RD_BUFFER_CONTENTS,
   RD_GPU_ID,
   RD_CHIP_ID,
   RD_SHADER_LOG_BUFFER, /* Specifies buffer which has logs from shaders */
   RD_CP_LOG_BUFFER,     /* Specifies buffer which has logs from CP */
   RD_WRBUFFER,          /* Specifies buffer which has data that needs to be written out to a file */
};

/* RD_PARAM types: */
enum rd_param_type {
   RD_PARAM_SURFACE_WIDTH,
   RD_PARAM_SURFACE_HEIGHT,
   RD_PARAM_SURFACE_PITCH,
   RD_PARAM_COLOR,
   RD_PARAM_BLIT_X,
   RD_PARAM_BLIT_Y,
   RD_PARAM_BLIT_WIDTH,
   RD_PARAM_BLIT_HEIGHT,
   RD_PARAM_BLIT_X2, /* BLIT_X + BLIT_WIDTH */
   RD_PARAM_BLIT_Y2, /* BLIT_Y + BLIT_WIDTH */
};
#endif /* REDUMP_H_ */

struct piano_rd_buffer {
   uint64_t iova;
   uint64_t bytes;
   const void *data; /* NULL when the BO has no readable CPU mapping */
};

struct piano_rd_cmdstream {
   uint64_t iova;
   uint32_t dwords;
};

/* Copy the configured path once. The caller closes each returned directory. */
bool piano_capture_path(char path[PATH_MAX], const char *dir);
int piano_capture_open_dir(const char *path);

/* Returns true when PIANO_DIRECT_RD_DUMP is set to a non-empty directory. */
bool piano_direct_rd_enabled(void);

/* Writes one Direct submit to DIR/<pid>-<n>.rd (gzip-compressed freedreno rd
 * format, matching Mesa's fd_rd_output) while total written disk bytes stay
 * within PIANO_DIRECT_RD_DUMP_MAX_MB (default 512 MiB). Stops cleanly at the
 * cap without leaving a partial or corrupt .rd file behind. */
bool piano_direct_rd_dump_submit(uint64_t chip_id,
                                 const char *cmd_name,
                                 const char *marker,
                                 const struct piano_rd_buffer *buffers,
                                 size_t buffer_count,
                                 const struct piano_rd_cmdstream *cmdstreams,
                                 size_t cmdstream_count);

#ifdef __cplusplus
}
#endif
