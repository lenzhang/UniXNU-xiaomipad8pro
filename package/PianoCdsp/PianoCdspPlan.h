// SPDX-License-Identifier: BSD-2-Clause-Patent
// The CDSP's bring-up plan as data and pure functions, so the host tests drive every decision the kernel shell executes:
// the boot-argument gate (nothing is mapped or written without piano-cdsp=1), the step table (which step runs under which
// knobs, where piano-cdsp-stop truncates), the two PAS images and their SCM words, the nsp_noc BCM "CO0" vote, the SMP2P/GLINK facts of the CDSP edge, and the stop handshake's bits.
//
// Hardware facts as data (the Linux reference tree linux-sm8750-piano@51d2821, tag piano-v1.6.4; the CDSP node is the
// upstream sm8750.dtsi one, status "disabled", which Ubuntu enables and boots through the sm8650-cdsp-pas resource data):
//   - remoteproc@32300000: PAS 18 (cdsp.mdt) and 0x25 (cdsp_dtb.mdt), crash SMEM item 601 (global), load_state "cdsp"
//     through the AOSS QMP, wdog GIC SPI 578 (we poll instead, as the ADSP driver does);
//   - carve-outs cdsp@9d200000 + 25 MiB and q6-cdsp-dtb@9eb00000 + 512 KiB (the first is the one the NPU lane's S0 freed;
//     PianoDspMemory.h no longer puts anything inside it);
//   - smp2p-cdsp: SMEM items 94 (in, the DSP's "slave-kernel") and 432 (out, our "master-kernel"), remote pid 5; the
//     slave's bits are fatal 0, ready 1, handover 2, stop-ack 3, shutdown-ack 7; our stop is master-kernel bit 0;
//   - glink edge "cdsp": IPCC client 6 (IPCC_CLIENT_CDSP), signals GLINK_QMP 0 and SMP2P 2; SMEM items 478 (descriptor,
//     32 bytes), 479 (our FIFO, 16 KiB), 480 (the DSP's FIFO) - the native-GLINK item ids every edge uses, allocated in
//     the remote pid's partition (drivers/rpmsg/qcom_glink_smem.c);
//   - proxy power domains cx, mxc, nsp: Linux votes each to INT_MAX until the DSP's handover (qcom_pas_pds_enable), i.e.
//     the highest cmd-db level, exactly the ADSP's lcx/lmx proxy votes;
//   - interconnect nsp_noc MASTER_CDSP_PROC -> SLAVE_EBI1 through the BCM "CO0": its BIT(0) enable mask stays
//     voted for the session. The CDSP PAS descriptor has no Linux boot bandwidth vote.
#ifndef PIANO_CDSP_PLAN_H
#define PIANO_CDSP_PLAN_H
#include <stddef.h>
#include <stdint.h>
#include "QcomGlink.h"
#include "../PianoA830/board/PianoGpuInputs.h"  /* PIANO_GPU_IRQ_SCM_WAITQ: the live DT's GIC INTID (SPI + 32) */
#ifdef __cplusplus
extern "C" {
#endif

#define PIANO_CDSP_PAS 18u            /* cdsp.mdt */
#define PIANO_CDSP_PAS_DTB 0x25u      /* cdsp_dtb.mdt */
#define PIANO_CDSP_MEM 0x9d200000ull  /* cdsp@9d200000, 25 MiB no-map (the S0-freed carve-out) */
#define PIANO_CDSP_MEM_BYTES 0x1900000ull
#define PIANO_CDSP_DTB_MEM 0x9eb00000ull  /* q6-cdsp-dtb@9eb00000, 512 KiB */
#define PIANO_CDSP_DTB_MEM_BYTES 0x80000ull
#define PIANO_CDSP_REMOTE_PID 5u      /* SMEM host id 5 */
#define PIANO_CDSP_SMP2P_OUT 432u     /* smp2p-cdsp out item, our "master-kernel" */
#define PIANO_CDSP_SMP2P_IN 94u       /* smp2p-cdsp in item, the DSP's "slave-kernel" */
#define PIANO_CDSP_GLINK_DESC 478u    /* SMEM_GLINK_NATIVE_XPRT_DESCRIPTOR */
#define PIANO_CDSP_GLINK_TX 479u      /* SMEM_GLINK_NATIVE_XPRT_FIFO_0 (ours) */
#define PIANO_CDSP_GLINK_RX 480u      /* SMEM_GLINK_NATIVE_XPRT_FIFO_1 (the DSP's) */
#define PIANO_CDSP_GLINK_FIFO 0x4000u /* qcom_glink_smem allocates SZ_16K for FIFO_0 */
#define PIANO_CDSP_IPCC_CLIENT 6u     /* IPCC_CLIENT_CDSP; the AOP's QMP doorbell stays client 0 */
#define PIANO_CDSP_CRASH_ITEM 601u    /* crash_reason_smem (global partition) */
#define PIANO_CDSP_LOAD_STATE_NAME "cdsp"

/* slave-kernel (the DSP's item 94) bits */
#define PIANO_CDSP_SLAVE_FATAL (1u << 0)
#define PIANO_CDSP_SLAVE_READY (1u << 1)
#define PIANO_CDSP_SLAVE_HANDOVER (1u << 2)
#define PIANO_CDSP_SLAVE_STOP_ACK (1u << 3)
#define PIANO_CDSP_SLAVE_SHUTDOWN_ACK (1u << 7)
/* master-kernel (our item 432) bits */
#define PIANO_CDSP_MASTER_STOP (1u << 0)

/* sm8750.c bcm_co0 uses enable_mask BIT(0) in the Y field. */
#define PIANO_CDSP_BCM_NAME "CO0"
#define PIANO_CDSP_CO0_ON  0x60000001u  /* commit, valid, X = 0, Y = BIT(0) */
#define PIANO_CDSP_CO0_OFF 0x40000000u  /* commit, both fields zero, valid clear */
#define PIANO_CDSP_XO_ON 3u            /* RPMH_CXO_CLK active vote to xo.lvl */

/* The steps of a bring-up (the numbers the sysctl and the log use; piano-cdsp-stop=N ends before step N). */
enum {
    PIANO_CDSP_MAPPED = 1,
    PIANO_CDSP_SURVEYED = 2,
    PIANO_CDSP_FIRMWARE = 3,
    PIANO_CDSP_SMP2P = 4,
    PIANO_CDSP_DOORBELLS = 5,
    PIANO_CDSP_LOAD_STATE = 6,
    PIANO_CDSP_RAILS = 7,
    PIANO_CDSP_DTB_META = 8,
    PIANO_CDSP_DTB_INIT = 9,
    PIANO_CDSP_DTB_MEMSETUP = 10,
    PIANO_CDSP_DTB_SEGMENTS = 11,
    PIANO_CDSP_DTB_AUTH = 12,
    PIANO_CDSP_DSP_META = 13,
    PIANO_CDSP_DSP_INIT = 14,
    PIANO_CDSP_DSP_MEMSETUP = 15,
    PIANO_CDSP_DSP_SEGMENTS = 16,
    PIANO_CDSP_DSP_AUTH = 17,
    PIANO_CDSP_READY = 18,
    PIANO_CDSP_GLINK = 19,
    PIANO_CDSP_HANDOVER = 20,
    PIANO_CDSP_STOPPED = 21,
};
const char *piano_cdsp_stage_name(int stage);

/* The boot-argument knobs (piano-cdsp=N and its sub-knobs; the shell reads them, these are their meanings). */
typedef struct {
    uint32_t enabled;   /* piano-cdsp=1: the only value that lets the driver touch anything */
    uint32_t delay;     /* seconds before the bring-up (piano-cdsp-delay, default 15) */
    uint32_t stop;      /* stop before step N (piano-cdsp-stop; 0: none) */
    uint32_t qmp;       /* the AOSS load_state (piano-cdsp-qmp, default on) */
    uint32_t rpmh;      /* the cx/mxc/nsp + CO0 votes (piano-cdsp-rpmh, default on) */
    uint32_t trace;     /* announce every RSC/IPCC write (piano-cdsp-trace, default on) */
    uint32_t map;       /* carve-out mapping 0 write-combined, 1 Device-nGnRE, 2 Device-nGnRnE (piano-cdsp-map) */
    uint32_t loadFirst; /* an image's segments before init_image and mem_setup (piano-cdsp-load-first) */
    uint32_t irq;       /* piano-cdsp-irq: use PianoPower's IPCC receive interrupt (default on) */
} PianoCdspKnobs;

PianoCdspKnobs piano_cdsp_knobs_default(void);
/* 1 when the bring-up may map a window or write anything at all (piano-cdsp=1). Without it the driver is inert. */
int piano_cdsp_requested(const PianoCdspKnobs *k);
/* 1 when step may run under these knobs: the gate (nothing without enabled), the skip rules (load_state without qmp,
 * rails without rpmh), and piano-cdsp-stop (every step from stop on refuses; the earlier ones stay as they are). */
int piano_cdsp_step_allowed(const PianoCdspKnobs *k, int step);

/* The two images in bring-up order: the DTB first (its own authenticated image), then the DSP. */
typedef struct {
    const char *name;
    uint32_t pas;
    uint64_t base, size; /* the carve-out the segments go into */
} PianoCdspImage;
void piano_cdsp_images(PianoCdspImage out[2]);

/* One secure call of a PAS sequence. op 0/1/2 are an image's init_image, mem_setup, auth_and_reset; op 3 is a
 * shutdown. memsetup's span is the image's relocatable span (the kernel passes qcom_mdt_span's value). */
enum { PIANO_CDSP_OP_INIT = 0, PIANO_CDSP_OP_MEMSETUP = 1, PIANO_CDSP_OP_AUTH = 2, PIANO_CDSP_OP_SHUTDOWN = 3 };
typedef struct {
    int op;
    uint32_t pas;
    uint64_t a0, a1; /* INIT: metadata physical; MEMSETUP: base, span; others 0 */
} PianoCdspOp;
int piano_cdsp_image_op(const PianoCdspImage *img, int step, uint64_t meta_phys, uint64_t span, PianoCdspOp *out);
/* The shutdowns in the stop's order: the DSP first, then its DTB. Returns the count written (0..2). */
int piano_cdsp_shutdown_ops(int dsp, int dtb, PianoCdspOp out[2]);

/* The SCM words an op takes (the fids and ARGINFO of Sm8750Scm's PAS helpers, as data so the host tests pin them:
 * INIT SM8750_SCM_PAS_INIT_IMAGE ARGS(2, Val, Rw), MEMSETUP SM8750_SCM_PAS_MEM_SETUP ARGS(3),
 * AUTH SM8750_SCM_PAS_AUTH_AND_RESET ARGS(1), SHUTDOWN the PIL service's cmd 6, ARGS(1)). */
int piano_cdsp_op_words(const PianoCdspOp *op, uint32_t *fid, uint32_t *arginfo, uint64_t args[4]);

/* Linux shares memory-region[2] with CDSP, while retaining HLOS access.
 * The payload is little-endian, as is the native SM8750 kernel. Each record
 * starts on its own 64-byte boundary, including the indirect SCM arguments. */
#define PIANO_CDSP_GLOBAL_SYNC 0x82600000ull
#define PIANO_CDSP_GLOBAL_SYNC_BYTES 0x100000ull
#define PIANO_CDSP_SHARE_FID 0x42000c16u
#define PIANO_CDSP_SHARE_ARGINFO 0x1117u  /* 7 args: RO, VAL, RO, VAL, RO, VAL, VAL */
typedef struct {
    uint32_t vmid, perm;
    uint64_t context;
    uint32_t context_size, reserved;
} PianoCdspVmPerm;

typedef struct {
    uint32_t source;
    uint8_t pad_source[60];
    uint64_t base, size;
    uint8_t pad_map[48];
    PianoCdspVmPerm dest[2];
    uint8_t pad_dest[16];
    uint64_t indirect[7];
} PianoCdspShare;

void piano_cdsp_share(PianoCdspShare *share, uint64_t phys, uint64_t regs[4]);

/* The GLINK descriptor's four words to the two FIFOs (the native transport's layout: our tail/head, then the
 * remote's; our FIFO's bytes are txf). */
void piano_cdsp_glink_wire(const volatile uint32_t *desc, volatile uint8_t *txf, uint32_t txf_bytes, QcomGlinkFifo *tx,
                           QcomGlinkFifo *rx);

/* The stop handshake, as data: what we set (master-kernel stop bit) and what we wait for (slave-kernel stop-ack). */
#define PIANO_CDSP_STOP_SET PIANO_CDSP_MASTER_STOP
#define PIANO_CDSP_STOP_WAIT PIANO_CDSP_SLAVE_STOP_ACK

/* One bounded bring-up retry after a full tear-down: at most once per boot, only after the first failed bring-up, only
 * when the tear-down released everything, never after a stop request. Pure state (the host tests pin it). stage is the
 * failed step as gStage holds it (negative); error is its code. */
typedef struct {
    uint32_t failures;                  /* failed bring-ups recorded */
    uint32_t retries;                   /* retries performed (0 or 1) */
    int32_t first_stage, first_error;   /* the first failure's step and error */
    int32_t last_stage, last_error;     /* the latest failure's step and error */
} PianoCdspRetryState;
void piano_cdsp_retry_init(PianoCdspRetryState *state);
/* Record a failed bring-up and its tear-down: returns 1 to retry bringUp() once now (first failure, tear-down complete,
 * no stop requested), 0 to park. first_stage/first_error keep the first failure; retries counts the retry. */
int piano_cdsp_retry_after_teardown(PianoCdspRetryState *state, int teardown_complete, int stop_requested, int stage, int error);

/* The "the DSP is running already" guard of bringUp(): 1 = refuse. first_boot is 1 only for the first bring-up of the
 * boot; a restart after a stop and the one retry after a complete tear-down are not subject to the guard (it exists
 * for a DSP started before us at first boot). slave_bits is gSlaveBits (-1: unknown). */
int piano_cdsp_already_running(int first_boot, int32_t slave_bits);
/* What a system sleep does with the CDSP: 1 = it stays loaded and running, 0 = the whole stop (PAS shutdown).
 * Linux's remoteproc and PAS drivers have no suspend step: the CDSP stays up, and an idle one takes its own CX and DDR votes back
 * and collapses by itself. One that is shut down leaves the votes of that moment in the AOP: with the stop before every sleep, CX
 * was held by "cdsp" and "ddr-aux" through all of the sleep, and by no "cdsp" awake with an idle CDSP (tablet 1, 2027-01-01, W-522).
 * Only a CDSP that is up, handed over (its votes are its own, our proxies are gone) and healthy may stay. */
int piano_cdsp_sleeps_running(int up, int handed_over, int fatal, int glink_broken);

/* The SCM baseline/stall lines' GICv3 snapshot (PianoCdsp.cpp scmGicLog): the distributor GICD (0x10000 bytes) and the calling
 * CPU's redistributor frame in GICR (0x40000 bytes each, 8 CPUs), read through callbacks so the host tests model the
 * device. Offsets are from the window base; every 32-bit read is 4-aligned, every 64-bit read 8-aligned, nothing is
 * read outside a mapped window or outside the calling CPU's GICR frame (none at all for cpu >= 8). */
enum { PIANO_CDSP_GIC_GICD = 0, PIANO_CDSP_GIC_GICR = 1 };
enum { PIANO_CDSP_GIC_GICD_BYTES = 0x10000, PIANO_CDSP_GIC_GICR_BYTES = 0x40000, PIANO_CDSP_GIC_CPUS = 8 };
enum { PIANO_CDSP_GIC_WAITQ_INTID = PIANO_GPU_IRQ_SCM_WAITQ };
typedef uint32_t (*PianoCdspGicRead32)(void *cookie, int window, uint32_t offset);
typedef uint64_t (*PianoCdspGicRead64)(void *cookie, int window, uint32_t offset);
typedef struct {
    unsigned id;
    uint32_t en, act, grp, pri;
    uint64_t router;
    uint32_t pend;              /* wait-queue state; generic pending-list entries are known pending */
} PianoCdspGicPending;
typedef struct {
    unsigned cpu;
    int gicd_ok, gicr_ok;       /* window mapped (GICR also requires cpu < PIANO_CDSP_GIC_CPUS) */
    uint32_t gicr_pend, gicr_act, gicr_en;
    uint32_t pend[31], act[31]; /* GICD_ISPENDR / GICD_ISACTIVER words 1..31 */
    uint32_t pending;           /* pending SPI INTIDs 32..1019 (bits above 1019 in word 31 ignored) */
    unsigned listed;            /* pending SPIs recorded (at most 4) */
    PianoCdspGicPending first[4];
    uint32_t top_word;          /* highest pending word 31 bits (INTID <= 1019) */
    unsigned top_word_at;
    PianoCdspGicPending wq;     /* secure world's wait-queue INTID, whether pending or not */
} PianoCdspGicSnapshot;
typedef struct {
    unsigned cpu;
    uint64_t daif, pmr, hppir1;
    uint32_t resumes, calls;
    uint64_t session;
    uint32_t resume_min_us, resume_max_us;
} PianoCdspGicLine;
/* The per-CPU reads (GICR frame of cpu) and the distributor walk (GICD), split so scmGicLog can take the per-CPU part
 * with interrupts masked; piano_cdsp_gic_snapshot does both. */
void piano_cdsp_gic_cpu(PianoCdspGicRead32 read32, void *cookie, unsigned cpu, int have_gicr, PianoCdspGicSnapshot *out);
void piano_cdsp_gic_dist(PianoCdspGicRead32 read32, PianoCdspGicRead64 read64, void *cookie, int have_gicd,
                         PianoCdspGicSnapshot *out);
void piano_cdsp_gic_snapshot(PianoCdspGicRead32 read32, PianoCdspGicRead64 read64, void *cookie, unsigned cpu,
                             int have_gicd, int have_gicr, PianoCdspGicSnapshot *out);
/* The GIC report is newline-separated lines, each starting "smc: gic baseline P/N: " or "smc: stall P/N: " (P of N):
 * the secure wait-queue state (wq994=[...]), the stall's request fields (stall only), cpu / daif / PMR / enables, then
 * the pending GICD words and the detailed INTIDs; long pending lists continue on further lines and the pending SPIs
 * beyond the detailed ones are the explicit "(+N more)". PianoCdsp.cpp prints each line as "PianoCdsp: <line>\n", so
 * a formatted line is at most PIANO_CDSP_GIC_LINE_MAX bytes and the printed line (11-byte prefix and newline included)
 * at most PIANO_CDSP_GIC_CONSOLE_LINE_MAX (200) bytes; the whole report is at most PIANO_CDSP_GIC_REPORT_MAX bytes.
 * Each writer always terminates buf when size > 0 and returns the length snprintf would have written. */
#define PIANO_CDSP_GIC_CONSOLE_LINE_MAX 200
#define PIANO_CDSP_GIC_LINE_MAX 188
#define PIANO_CDSP_GIC_REPORT_MAX 2560
/* Writes the stall report ("smc: stall P/N: ...", with the request/resume/session fields) into buf. */
size_t piano_cdsp_gic_format(char *buf, size_t size, const PianoCdspGicLine *line, const PianoCdspGicSnapshot *s);
/* The start-of-day report ("smc: gic baseline P/N: ..."), with no request/resume/session fields. */
size_t piano_cdsp_gic_baseline_format(char *buf, size_t size, const PianoCdspGicLine *line,
                                      const PianoCdspGicSnapshot *s);

/* ---- the active-session DDR bandwidth vote (Linux SM8750 CDSP interconnect) ----
 * Linux's remoteproc q6v5 votes icc_set_bw(path, 0, UINT_MAX) while the remoteproc session is active and (0, 0) when it
 * ends. On sm8750 the CDSP's path nsp_noc MASTER_CDSP_PROC -> gem_noc SLAVE_LLCC -> mc_virt SLAVE_EBI1 includes three
 * BCMs SH0 (qns_llcc bandwidth: buswidth 16), MC0 (mc_virt's DDR bandwidth: buswidth 4) and ACV (its enable mask
 * BIT(0)); the nsp_noc CO0 mask stays as before. The DDR shared voter merges CDSP peak demand only while FastRPC has live
 * processes and a valid cool sample. Withdrawing it preserves all current host votes. The thermal latch follows the
 * 45/48/55 C bands: hot at >= 48 C, clear strictly below 45 C. */
#define PIANO_CDSP_DDR_SH_NAME "SH0"
#define PIANO_CDSP_DDR_MC_NAME "MC0"
#define PIANO_CDSP_DDR_ACV_NAME "ACV"
#define PIANO_CDSP_DDR_PEAK_KBPS UINT32_MAX   /* Linux q6v5's peak UINT_MAX; the SH0/MC0 fields clamp to 0x3fff */
#define PIANO_CDSP_DDR_SH_BUSWIDTH 16u        /* qns_llcc's buswidth in Linux sm8750.c (bcm_aggregate) */
#define PIANO_CDSP_DDR_MC_BUSWIDTH 4u         /* ebi's buswidth in Linux sm8750.c (bcm_aggregate) */
#define PIANO_CDSP_DDR_VOTE_MASK 0x3fffu
#define PIANO_CDSP_THERMAL_WARM_MC 45000
#define PIANO_CDSP_THERMAL_HOT_MC 48000
#define PIANO_CDSP_THERMAL_CRIT_MC 55000
typedef struct {
    uint32_t sh0_addr, mc0_addr, acv_addr;
    uint32_t sh0_unit, mc0_unit, sh0_vcd, mc0_vcd, acv_vcd;
    uint16_t sh0_width, mc0_width;
    uint8_t valid;
} PianoCdspDdrBcms;
typedef struct { uint32_t addr, data; } PianoCdspDdrCmd;
typedef struct {
    PianoCdspDdrCmd cmd[3];
    uint32_t count, wait_mask;
} PianoCdspDdrWords;
/* One BCM aux record of cmd-db: le32 unit, le16 width, u8 vcd, u8 reserved (>= 8 bytes). 0 or -1. */
int piano_cdsp_bcm_aux(const uint8_t *aux, uint32_t len, uint32_t *unit, uint16_t *width, uint8_t *vcd);
/* Linux bcm_aggregate's field: floor(kbps * width / buswidth * 1000 / unit), clamped to [1, 0x3fff] (0 for 0). */
uint32_t piano_cdsp_ddr_field(uint32_t kbps, uint16_t width, uint32_t unit, uint32_t buswidth);
/* Thermal hysteresis: hot at >= 48 C (55 C critical included), clear strictly below 45 C, an invalid reading holds. */
int piano_cdsp_ddr_hot(int hot, int32_t milli_c, int valid);
int piano_cdsp_ddr_wanted(uint32_t sessions, int suspended, int hot, int valid);
/* CDSP contribution only. VCD order and commits follow bcm-voter.c. */
int piano_cdsp_ddr_active_words(const PianoCdspDdrBcms *b, PianoCdspDdrWords *out);
enum { PIANO_CDSP_DDR_NOTHING = 0, PIANO_CDSP_DDR_APPLY = 1, PIANO_CDSP_DDR_RELEASE = 2 };
enum { PIANO_CDSP_DDR_OFF = 0, PIANO_CDSP_DDR_HELD = 1, PIANO_CDSP_DDR_UNCERTAIN = 2 };
int piano_cdsp_ddr_action(int installed, uint32_t sessions, int suspended, int hot, int valid);
/* A failed transaction may still complete. Retry according to current demand in either direction. */
int piano_cdsp_ddr_commit(int installed, int action, int ok);

#ifdef __cplusplus
}
#endif
#endif
