// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoCdspPlan.h's implementation: pure data and arithmetic, no hardware, so the same objects run in the kernel and in
// the host tests.
#include "PianoCdspPlan.h"

const char *piano_cdsp_stage_name(int stage)
{
    static const char *const names[] = {
        "none",
        "windows mapped",
        "surveyed",
        "firmware opened",
        "SMP2P item",
        "doorbells",
        "AOSS load_state",
        "cx/mxc/nsp votes + nsp_noc",
        "DTB metadata",
        "DTB PAS init_image",
        "DTB PAS mem_setup",
        "DTB segments",
        "DTB PAS auth_and_reset",
        "DSP metadata",
        "DSP PAS init_image",
        "DSP PAS mem_setup",
        "DSP segments",
        "DSP PAS auth_and_reset",
        "DSP ready",
        "GLINK version agreed",
        "handover (proxy votes off)",
        "stopped",
    };
    const int s = stage < 0 ? -stage : stage;
    return s < (int)(sizeof names / sizeof names[0]) ? names[s] : "?";
}

PianoCdspKnobs piano_cdsp_knobs_default(void)
{
    const uint32_t enabled = 1; /* piano-cdsp defaults on (S47+); piano-cdsp=0 turns it off */
    return (PianoCdspKnobs){enabled, 15, 0, 1, 1, 1, 0, 0, 1};
}

int piano_cdsp_requested(const PianoCdspKnobs *k)
{
    return k && k->enabled == 1;
}

int piano_cdsp_step_allowed(const PianoCdspKnobs *k, int step)
{
    if (!piano_cdsp_requested(k)) return 0;
    if (k->stop && step >= (int)k->stop) return 0;
    if (step == PIANO_CDSP_LOAD_STATE) return k->qmp != 0;
    if (step == PIANO_CDSP_RAILS) return k->rpmh != 0;
    return step >= PIANO_CDSP_MAPPED && step <= PIANO_CDSP_STOPPED;
}

void piano_cdsp_images(PianoCdspImage out[2])
{
    out[0] = (PianoCdspImage){"DTB", PIANO_CDSP_PAS_DTB, PIANO_CDSP_DTB_MEM, PIANO_CDSP_DTB_MEM_BYTES};
    out[1] = (PianoCdspImage){"DSP", PIANO_CDSP_PAS, PIANO_CDSP_MEM, PIANO_CDSP_MEM_BYTES};
}

int piano_cdsp_image_op(const PianoCdspImage *img, int step, uint64_t meta_phys, uint64_t span, PianoCdspOp *out)
{
    if (!img || !out || !img->pas) return -1;
    switch (step) {
    case 0:
        *out = (PianoCdspOp){PIANO_CDSP_OP_INIT, img->pas, meta_phys, 0};
        return 0;
    case 1:
        *out = (PianoCdspOp){PIANO_CDSP_OP_MEMSETUP, img->pas, img->base, span};
        return 0;
    case 2:
        *out = (PianoCdspOp){PIANO_CDSP_OP_AUTH, img->pas, 0, 0};
        return 0;
    default:
        return -1;
    }
}

int piano_cdsp_shutdown_ops(int dsp, int dtb, PianoCdspOp out[2])
{
    if (!out) return -1;
    int n = 0;
    if (dsp) out[n++] = (PianoCdspOp){PIANO_CDSP_OP_SHUTDOWN, PIANO_CDSP_PAS, 0, 0};
    if (dtb) out[n++] = (PianoCdspOp){PIANO_CDSP_OP_SHUTDOWN, PIANO_CDSP_PAS_DTB, 0, 0};
    return n;
}

int piano_cdsp_op_words(const PianoCdspOp *op, uint32_t *fid, uint32_t *arginfo, uint64_t args[4])
{
    if (!op || !fid || !arginfo || !args) return -1;
    args[0] = args[1] = args[2] = args[3] = 0;
    switch (op->op) {
    case PIANO_CDSP_OP_INIT:
        /* Sm8750ScmPasInitImage: 0x42000201, the metadata's physical address must be 4 KiB aligned. */
        if (!op->a0 || (op->a0 & 0xfff)) return -2;
        *fid = 0x42000201u;
        *arginfo = (2u) | (0u << 4) | (2u << 6); /* SM8750_SCM_ARGS(2, Val, Rw, 0, 0) */
        args[0] = op->pas;
        args[1] = op->a0;
        return 0;
    case PIANO_CDSP_OP_MEMSETUP:
        /* Sm8750ScmPasMemSetup: 0x42000202, the relocatable span must be 4 KiB aligned with the base. */
        if (!op->a0 || !op->a1 || (op->a0 & 0xfff) || (op->a1 & 0xfff)) return -2;
        *fid = 0x42000202u;
        *arginfo = 3u; /* SM8750_SCM_ARGS(3, 0, 0, 0, 0) */
        args[0] = op->pas;
        args[1] = op->a0;
        args[2] = op->a1;
        return 0;
    case PIANO_CDSP_OP_AUTH:
        *fid = 0x42000205u;
        *arginfo = 1u; /* SM8750_SCM_ARGS(1, 0, 0, 0, 0) */
        args[0] = op->pas;
        return 0;
    case PIANO_CDSP_OP_SHUTDOWN:
        /* PianoAdsp's shutdownPas: the PIL service's command 6, one argument. */
        *fid = 0x42000206u;
        *arginfo = 1u;
        args[0] = op->pas;
        return 0;
    default:
        return -1;
    }
}

void piano_cdsp_share(PianoCdspShare *share, uint64_t phys, uint64_t regs[4])
{
    enum { Hlos = 3, Cdsp = 0x1e, ReadWrite = 6 };
    *share = (PianoCdspShare){
        .source = Hlos,
        .base = PIANO_CDSP_GLOBAL_SYNC,
        .size = PIANO_CDSP_GLOBAL_SYNC_BYTES,
        .dest = {{.vmid = Hlos, .perm = ReadWrite}, {.vmid = Cdsp, .perm = ReadWrite}},
        .indirect = {sizeof share->source, phys + offsetof(PianoCdspShare, dest), sizeof share->dest, 0},
    };
    regs[0] = phys + offsetof(PianoCdspShare, base);
    regs[1] = sizeof share->base + sizeof share->size;
    regs[2] = phys + offsetof(PianoCdspShare, source);
    regs[3] = phys + offsetof(PianoCdspShare, indirect);
}

void piano_cdsp_retry_init(PianoCdspRetryState *state)
{
    if (state) *state = (PianoCdspRetryState){0};
}

int piano_cdsp_retry_after_teardown(PianoCdspRetryState *state, int teardown_complete, int stop_requested, int stage, int error)
{
    if (!state) return 0;
    if (!state->failures) {
        state->first_stage = stage;
        state->first_error = error;
    }
    state->failures++;
    state->last_stage = stage;
    state->last_error = error;
    if (state->failures == 1 && state->retries == 0 && teardown_complete && !stop_requested) {
        state->retries = 1;
        return 1;
    }
    return 0;
}

void piano_cdsp_glink_wire(const volatile uint32_t *desc, volatile uint8_t *txf, uint32_t txf_bytes, QcomGlinkFifo *tx,
                           QcomGlinkFifo *rx)
{
    /* qcom_glink_smem's layout: words 0-1 are our FIFO's tail and head, 2-3 the remote's; FIFO_0 is ours. */
    if (!desc || !tx || !rx) return;
    tx->tail = (volatile uint32_t *)&desc[0];
    tx->head = (volatile uint32_t *)&desc[1];
    tx->data = txf;
    tx->length = txf_bytes;
    rx->tail = (volatile uint32_t *)&desc[2];
    rx->head = (volatile uint32_t *)&desc[3];
    rx->data = NULL;
    rx->length = 0;
}
