// SPDX-License-Identifier: BSD-2-Clause-Patent
// The FastRPC reverse file service's core (the NPU lane's S3): what PianoSensors' SensorsRpc.c serves for the
// sensors PD on the ADSP, reworked for the CDSP's unsigned shell, with the file backend behind an ops table so the
// host tests drive every call without a filesystem. The protocol facts are the QuRT base's (the DSP's own error
// numbers, the call blob's layout, the next2 pull): the DSP never sends us unsolicited GLINK data - every reverse
// call is pulled with a next2 invoke on our registered listener, exactly the sensors' serving loop.
//
// The serve arena (one pool allocation, uncached on the CPU):
//   0x00000 the primary in block   { u32 rctx; i32 result; u32 out_length; u32 in_capacity; }
//   0x00010 the primary out block  { u32 rctx; u32 handle; u32 sc; u32 length; } (+ the error text room)
//   0x00400 the in blob (0xf000)   the DSP's call bytes land here
//   0x10000 the out blob (0x10000) our answer's bytes
// Every access goes through the byte helpers on a NORMAL-memory shadow (the sensors' rule: nothing wide loads from
// the arena window); the call blob is copied into the shadow, served there, and its answer copied back before the
// next next2 - all done by the kernel shell, not here.
#ifndef PIANO_FASTRPC_FILES_H
#define PIANO_FASTRPC_FILES_H
#include <stddef.h>
#include <stdint.h>
#include "PianoFastrpcPlan.h"    /* pf_sc */
#include "PianoFastrpcWire.h"    /* PfWireArg */
#ifdef __cplusplus
extern "C" {
#endif

/* The serve arena's offsets (one pool allocation of PF_SERVE_BYTES). */
#define PF_SERVE_PRIM_IN 0x00000u
#define PF_SERVE_PRIM_OUT 0x00010u
#define PF_SERVE_IN_BLOB 0x00400u
#define PF_SERVE_IN_CAPACITY 0xf000u
#define PF_SERVE_OUT_BLOB 0x10000u
#define PF_SERVE_OUT_CAPACITY 0x10000u
#define PF_SERVE_BYTES 0x20000u
#define PF_SERVE_SHADOW_BYTES (PF_SERVE_IN_CAPACITY + PF_SERVE_OUT_CAPACITY)
#define PF_SERVE_ERROR_BYTES 64u
#define PF_SERVE_MAX_BUFFERS 8u
#define PF_SERVE_FILES 8u
#define PF_SERVE_FD_BASE 16u
#define PF_SERVE_PATH_MAX 128u

/* The DSP's own error numbers (the QuRT base's; the result of a served call). */
enum {PF_OK = 0, PF_EFAILED = 1, PF_ENOMEMORY = 2, PF_EBADPARM = 14, PF_EUNSUPPORTED = 20, PF_EBADSIZE = 0x4d};

/* Local interface handles (what our remotectl open answers with). */
#define PF_LOCAL_REMOTECTL 0u
#define PF_LOCAL_STD 1u
#define PF_LOCAL_MEM 2u
#define PF_LOCAL_MSGD 3u

typedef struct {
    uint8_t used;
    void *fh;
    uint64_t position, size;
} PfServeFile;

typedef struct {
    void *ctx;
    /* A read-only open; nonzero is the error the DSP sees (PF_* or an errno-like positive). */
    int (*open)(void *ctx, const char *path, void **fh, uint64_t *size);
    int (*read)(void *ctx, void *fh, uint64_t offset, uint8_t *to, uint32_t n);
    void (*close)(void *ctx, void *fh);
    /* Null when unset. "ADSP_LIBRARY_PATH" tells the shell where our libraries live. */
    const char *(*getenv)(void *ctx, const char *name);
    /* The DSP's stdout (fputs); 0 keeps it. The text is printable-checked already. */
    void (*print)(void *ctx, const char *bytes, uint32_t n);
    /* The DSP's heap (apps_mem's map64): the kernel allocates pool bytes (pa receives their physical address) and
     * runs the INIT_MMAP invoke; nonzero is the error. dsp_vaddr receives the DSP's answer (its virtual address). */
    int (*memmap)(void *ctx, uint64_t len, uint64_t *pa, uint64_t *dsp_vaddr);
} PfFs;

typedef struct {
    PfFs fs;
    PfServeFile file[PF_SERVE_FILES];
    const char *library_path;          /* what getenv("ADSP_LIBRARY_PATH") answers (a fixed string) */
    uint32_t next_id;                  /* the invoke context ids of the serve's own invokes */
    uint32_t rctx;                     /* the DSP call being answered */
    int32_t result;
    uint32_t out_length;
    uint64_t heap_used;
    char note[PF_SERVE_PATH_MAX];      /* the last unknown module, or the first missing path */
    char path[PF_SERVE_PATH_MAX];      /* the fopen_with_env candidate; the serve thread's scratch (one serveThread,
                                        * so no lock: the 16 KiB kernel stack stays clear of the path buffers) */
    /* counters */
    uint32_t calls, opens, missing, reads, refused, unknown;
    uint32_t unknown_handle, unknown_method, unknown_call;
    uint32_t file_map_fallbacks;
    uint64_t bytes;
} PfServe;

/* One call buffer: in buffers are read-only, out buffers are the answer's space (mutable). */
typedef struct {
    const uint8_t *p;
    uint32_t n;
} PfBuf;
typedef struct {
    uint8_t *p;
    uint32_t n;
} PfBufMut;

/* One pulled call after pf_serve_unpack: the buffers live in the shadow (in: c->shadow, out: c->shadow +
 * PF_SERVE_IN_CAPACITY). */
typedef struct {
    PfBuf in[PF_SERVE_MAX_BUFFERS];
    PfBufMut out[PF_SERVE_MAX_BUFFERS];
    unsigned in_count, out_count;
    uint32_t method;
} PfCall;

void pf_serve_init(PfServe *c, const PfFs *fs, const char *library_path);
void pf_serve_close(PfServe *c);

/* The next2 invoke, as data: the sc, the four mapped args over the arena (arena_dsp: the arena's DSP address),
 * the prim-in values before, and what the response left in the prim-out after. */
#define PF_NEXT2_SC pf_sc(4, 2, 2)   /* (next2, 2 in, 2 out); pf_sc comes from PianoFastrpcPlan.h */
void pf_next2_prepare(uint8_t *arena, uint64_t arena_dsp, uint32_t rctx, int32_t result, uint32_t out_length,
                      PfWireArg args[4]);
void pf_next2_reply(const uint8_t *arena, uint32_t *rctx, uint32_t *handle, uint32_t *sc, uint32_t *length);

/* Reads the DSP's call out of the in blob into the shadow and lays the call out (the out buffers zeroed in the
 * shadow's upper half). PF_OK, or PF_EBADPARM/PF_EBADSIZE/PF_ENOMEMORY. shadow is PF_SERVE_SHADOW_BYTES. */
int32_t pf_serve_unpack(PfServe *c, uint32_t sc, uint32_t length, uint8_t *shadow, PfCall *call);

/* Serves one call (the result is *also* c->result): the local dispatch remotectl/apps_std/apps_mem. Writes the
 * out bytes into the shadow, sets c->out_length. */
int32_t pf_serve_call(PfServe *c, uint32_t handle, uint32_t sc, uint32_t length, uint8_t *shadow, PfCall *call);

#ifdef __cplusplus
}
#endif
#endif
