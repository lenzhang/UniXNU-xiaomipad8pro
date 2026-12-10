// SPDX-License-Identifier: BSD-2-Clause-Patent
// The FastRPC forward driver's plan as data and pure functions, so the host tests drive every decision the kernel
// shell executes (the NPU lane's stage S3, RESEARCH.md row S3): the boot-argument gate (nothing runs without
// piano-cdsp=1 AND piano-fastrpc=1), the stage table, the compute context bank's streams and the DSP-side address
// arithmetic, the FastRPC wire constants (the scalar word, the remote method ids, the message layout), and the
// INIT_CREATE of the unsigned PD. The marshalling itself lives in PianoFastrpcWire, the DMA pool allocator in
// PianoFastrpcPool, the reverse file service in PianoFastrpcFiles.
//
// Hardware and firmware facts as data:
//   - the GLINK channel "fastrpcglink-apps-dsp" on PianoCdsp's edge "cdsp" (the S2 bring-up owns the edge; PianoCdsp
//     offers the channel to this kext through PianoCdspGlink.h);
//   - the unsigned PD's shell fastrpc_shell_unsigned_3 and its libc++ pair, read in place from the device's dsp_a
//     partition (cdsp/ in its FAT root; sha256 recorded in the host's inputs/firmware/npu/source.json, never a repo
//     blob). Ubuntu reads the same files from the same partition (firmware/npu/source.json of xiaomipad-8pro-mainline);
//   - compute context banks (sm8750.dtsi's fastrpc subtree): we use compute-cb@1 (reg 1) for every session, its
//     apps-SMMU streams 0x19c1 (primary), 0x0c21 and 0x0c01 (mask 0x40). Decision (evidence in S3-FASTRPC.md): the
//     streams go through BYPASS context banks (translation off, VA64), the way PianoSensors' PD does on the ADSP
//     (its compute-cb@3 streams, daily-proven on this board, same MMU-500 planner) and NativeUfs (SID 0x60) before
//     it; a DSP address is then (bank << 32) | physical address, with bank = the compute-cb's reg value, exactly
//     Linux's sid_offset arithmetic with its sid_pos=32 soc data. Real stage-1 translation (Ubuntu's way through
//     dma_map on the CB device) would need an SMMU page-table driver with TLB maintenance and fault handling that
//     this tree has no precedent for, while the DSP side cannot tell the modes apart (the shell receives pages[]
//     lists either way). Buffers must therefore sit below 4 GiB: Linux's CDSP dma width is 32 bits
//     (dma_addr_bits_cdsp=32). The VM supplies wired contiguous DMA buffers below that boundary, with write-combined
//     mappings on both the kernel and user sides.
#ifndef PIANO_FASTRPC_PLAN_H
#define PIANO_FASTRPC_PLAN_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* The compute context bank: compute-cb@1 of sm8750.dtsi's fastrpc subtree. */
#define PF_BANK 1u
#define PF_STREAM_PRIMARY 0x19c1u
#define PF_STREAM_ALT1 0x0c21u
#define PF_STREAM_ALT2 0x0c01u   /* the dtsi marks this one with mask 0x40; we take it as an exact id too */
#define PF_DSP_ADDR_BITS 32u     /* the dma width of the CDSP's compute banks (Linux's dma_addr_bits_cdsp) */

/* The internal pool capacity. Its physical base comes from the DMA allocator. */
#define PF_POOL_BYTES 0x1900000ull

/* The dsp_a partition's files (paths inside its FAT volume; the reverse file service maps the DSP's basenames to them). */
#define PF_DSPA_SHELL "cdsp/fastrpc_shell_unsigned_3"
#define PF_DSPA_LIBCXX "cdsp/libc++.so.1"
#define PF_DSPA_LIBCXXABI "cdsp/libc++abi.so.1"

/* The GLINK channel (qcom,glink-channels of the DT's fastrpc node). */
#define PF_CHANNEL_NAME "fastrpcglink-apps-dsp"

/* ---- the FastRPC wire constants (the ABI Linux's driver and the DSP shell agree on; data, not text) ---- */
#define PF_INIT_HANDLE 1u
#define PF_DSP_UTILITIES_HANDLE 2u
#define PF_LISTENER_HANDLE 3u       /* Qualcomm FastRPC adsp_listener.h */
#define PF_MAX_STATIC_HANDLE 20u
/* remote method ids of the init handle */
#define PF_RMID_INIT_ATTACH 0u
#define PF_RMID_INIT_RELEASE 1u
#define PF_RMID_INIT_MMAP 4u
#define PF_RMID_INIT_MUNMAP 5u
#define PF_RMID_INIT_CREATE 6u
#define PF_RMID_INIT_CREATE_ATTR 7u
#define PF_RMID_INIT_CREATE_STATIC 8u
#define PF_RMID_INIT_MEM_MAP 10u
#define PF_RMID_INIT_MEM_UNMAP 11u
/* protection domains */
#define PF_ROOT_PD 0u
#define PF_USER_PD 1u
#define PF_SENSORS_PD 2u
/* process attributes */
#define PF_MODE_UNSIGNED_MODULE (1u << 3)
#define PF_ATTR_SECUREMAP 1u
/* map flags the mmap request may carry */
#define PF_MMAP_ADD_PAGES 0x1000u    /* apps_mem rflags: the application processor gives the pages */
#define PF_INIT_FILELEN_MAX (2u * 1024u * 1024u)
#define PF_INIT_NAME_MAX 128u

/* The scalar word (Linux's REMOTE_SCALARS_* / FASTRPC_BUILD_SCALARS). */
static inline uint32_t pf_sc(uint32_t method, uint32_t in, uint32_t out) {
    return ((method & 0x1f) << 24) | ((in & 0xff) << 16) | ((out & 0xff) << 8);
}
static inline uint32_t pf_sc_inbufs(uint32_t sc) {return (sc >> 16) & 0xff;}
static inline uint32_t pf_sc_outbufs(uint32_t sc) {return (sc >> 8) & 0xff;}
static inline uint32_t pf_sc_inhandles(uint32_t sc) {return (sc >> 4) & 0x0f;}
static inline uint32_t pf_sc_outhandles(uint32_t sc) {return sc & 0x0f;}
static inline uint32_t pf_sc_length(uint32_t sc) {
    return pf_sc_inbufs(sc) + pf_sc_outbufs(sc) + pf_sc_inhandles(sc) + pf_sc_outhandles(sc);
}
static inline uint32_t pf_sc_method(uint32_t sc) {return (sc >> 24) & 0x1f;}

/* The 40-byte invoke message (client_id, tid, ctx, handle, sc, addr, size). */
#define PF_MSG_BYTES 40u
#define PF_RSP_BYTES 16u           /* what a response carries at least (ctx, retval, 4 pad) */
#define PF_CTX_SENTINEL 0xABCDABCDull  /* the PD-exit notification: dropped, never matched */
/* The context word: bits 7:0 the PD, 15:8 the context id (1..255), 63:16 the sequence. */
static inline uint64_t pf_ctx_make(uint32_t id, uint32_t seq, uint32_t pd) {
    return ((uint64_t)(seq & 0xffffffffu) << 16) | ((uint64_t)(id & 0xff) << 8) | (pd & 0xff);
}
static inline uint32_t pf_ctx_id(uint64_t ctx) {return (uint32_t)(ctx >> 8) & 0xff;}
static inline uint32_t pf_ctx_seq(uint64_t ctx) {return (uint32_t)(ctx >> 16);}
static inline uint32_t pf_ctx_pd(uint64_t ctx) {return (uint32_t)ctx & 0xff;}

/* DSP address arithmetic: the bank in bits 63:32 over a sub-4 GiB address. */
static inline uint64_t pf_dsp_addr(uint32_t bank, uint64_t below_4g) {
    return ((uint64_t)bank << 32) | (below_4g & 0xffffffffull);
}
static inline uint64_t pf_page_floor(uint64_t a) {return a & ~0xfffull;}
static inline uint64_t pf_page_span(uint64_t addr, uint64_t len) {
    return len ? pf_page_floor(addr + len - 1) - pf_page_floor(addr) + 0x1000ull : 0;
}
#define PF_ALIGN 128u              /* the inline args' alignment in the payload */
#define PF_FDLIST_MAX 16u
#define PF_CRCLIST_MAX 64u

/* The stages (the numbers the sysctl and the log use; piano-fastrpc-stop=N ends before stage N). */
enum {
    PF_WAIT_DSP = 1,   /* the CDSP's GLINK edge up (PianoCdsp's bring-up) */
    PF_SMMU = 2,       /* the compute-cb@1 streams through bypass banks */
    PF_POOL = 3,       /* the carve-out window mapped, the pool live */
    PF_SHELL = 4,      /* fastrpc_shell_unsigned_3 read from dsp_a into a pool buffer */
    PF_CHANNEL = 5,    /* the fastrpcglink-apps-dsp channel opened */
    PF_INIT_CREATE = 6,/* the unsigned PD booted (the shell ELF, its init memory) */
    PF_LISTEN = 7,     /* the default listener registered (remotectl open, register, init2) */
    PF_SERVE = 8,      /* the reverse calls served, user invokes accepted */
    PF_STOPPED = 9,
};
const char *pf_stage_name(int stage);

/* The boot-argument knobs (piano-fastrpc=N and its sub-knobs). */
typedef struct {
    uint32_t enabled;   /* piano-fastrpc=1: the only value that runs anything */
    uint32_t delay;     /* seconds before the bring-up (piano-fastrpc-delay, default 3) */
    uint32_t stop;      /* stop before stage N (piano-fastrpc-stop; 0: none) */
    uint32_t smmu;      /* leave the streams alone (piano-fastrpc-smmu=0) */
    uint32_t trace;     /* announce every GLINK send and invoke (piano-fastrpc-trace, default on) */
    uint32_t selfpd;    /* boot the kernel's own unsigned PD at bring-up (piano-fastrpc-selfpd=1, default on) */
} PfKnobs;
PfKnobs pf_knobs_default(void);
int pf_requested(const PfKnobs *k);                 /* 1 when piano-cdsp=1 AND piano-fastrpc=1 */
int pf_stage_allowed(const PfKnobs *k, int stage);  /* the gate, the skip rules and piano-fastrpc-stop */

/* The INIT_CREATE argument plan (pure): what the four in-buffers carry for an unsigned PD with the given facts.
 * file/imem are mapped pool buffers (their DSP addresses); the name is NUL-terminated, at most PF_INIT_NAME_MAX.
 * attrs != 0 selects RMID 7. Returns 0, negative on bad arguments (imem 0, name empty, filelen over the cap). */
typedef struct {
    uint32_t client_id;
    uint32_t attrs;      /* the process attributes word (PF_MODE_UNSIGNED_MODULE at least) */
    uint32_t siglen;
    const char *name;
    uint64_t file_dsp, file_len;   /* the shell ELF as a mapped buffer */
    uint64_t imem_dsp, imem_len;   /* the PD's init memory */
} PfInitCreate;
int pf_init_create_plan(const PfInitCreate *in, uint32_t *sc, uint64_t pages_addr[1], uint64_t pages_size[1],
                        uint8_t inbuf[24], uint32_t *rmid);

/* The INIT_CREATE init memory's size (Linux's formula): ALIGN(max(PF_INIT_FILELEN_MAX, 4 * filelen), 1 MiB). */
uint64_t pf_init_mem_bytes(uint64_t filelen);

#ifdef __cplusplus
}
#endif
#endif
