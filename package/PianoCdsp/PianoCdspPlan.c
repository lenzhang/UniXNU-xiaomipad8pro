// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoCdspPlan.h's implementation: pure data and arithmetic, no hardware, so the same objects run in the kernel and in
// the host tests.
#include "PianoCdspPlan.h"
/* Both the host tests (stdio.h) and the kext (kernel libkern) provide snprintf; the kext recipe has no stdio.h. */
int snprintf(char *buf, size_t size, const char *format, ...);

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

int piano_cdsp_already_running(int first_boot, int32_t slave_bits)
{
    return first_boot && slave_bits >= 0 && ((uint32_t)slave_bits & PIANO_CDSP_SLAVE_READY) != 0;
}

void piano_cdsp_gic_cpu(PianoCdspGicRead32 read32, void *cookie, unsigned cpu, int have_gicr, PianoCdspGicSnapshot *out)
{
    if (!out) return;
    out->cpu = cpu;
    out->gicr_ok = have_gicr && read32 && cpu < PIANO_CDSP_GIC_CPUS;
    if (!out->gicr_ok) {
        out->gicr_pend = out->gicr_act = out->gicr_en = 0;
        return;
    }
    const uint32_t base = cpu * (uint32_t)PIANO_CDSP_GIC_GICR_BYTES;
    out->gicr_pend = read32(cookie, PIANO_CDSP_GIC_GICR, base + 0x10200);   /* GICR_ISPENDR0 */
    out->gicr_act = read32(cookie, PIANO_CDSP_GIC_GICR, base + 0x10300);    /* GICR_ISACTIVER0 */
    out->gicr_en = read32(cookie, PIANO_CDSP_GIC_GICR, base + 0x10100);     /* GICR_ISENABLER0 */
}

void piano_cdsp_gic_dist(PianoCdspGicRead32 read32, PianoCdspGicRead64 read64, void *cookie, int have_gicd,
                         PianoCdspGicSnapshot *out)
{
    if (!out) return;
    out->gicd_ok = have_gicd && read32 && read64;
    out->pending = 0;
    out->listed = 0;
    out->top_word = 0;
    out->top_word_at = 0;
    out->wq = (PianoCdspGicPending){.id = PIANO_CDSP_GIC_WAITQ_INTID};
    for (unsigned i = 0; i < 31; ++i) out->pend[i] = out->act[i] = 0;
    if (!out->gicd_ok) return;
    for (unsigned w = 1; w <= 31; ++w) {   /* SPI INTID 32..1019 */
        const uint32_t pv = read32(cookie, PIANO_CDSP_GIC_GICD, 0x200 + 4 * w);   /* GICD_ISPENDR */
        const uint32_t av = read32(cookie, PIANO_CDSP_GIC_GICD, 0x300 + 4 * w);   /* GICD_ISACTIVER */
        out->pend[w - 1] = pv;
        out->act[w - 1] = av;
        const uint32_t top_bits = w == 31 ? pv & 0x0fffffffu : pv;   /* INTID 992..1019 only */
        if (top_bits) {
            out->top_word = top_bits;
            out->top_word_at = w;
        }
        uint32_t bits = pv;
        while (bits) {
            const unsigned b = (unsigned)__builtin_ctz(bits);
            bits &= bits - 1;
            const unsigned id = w * 32 + b;
            if (id > 1019) continue;
            out->pending++;
            if (out->listed >= 4) continue;
            const uint32_t en = (read32(cookie, PIANO_CDSP_GIC_GICD, 0x100 + 4 * w) >> b) & 1u;    /* GICD_ISENABLER */
            const uint32_t act = (read32(cookie, PIANO_CDSP_GIC_GICD, 0x300 + 4 * w) >> b) & 1u;   /* GICD_ISACTIVER */
            const uint32_t grp = (read32(cookie, PIANO_CDSP_GIC_GICD, 0x080 + 4 * w) >> b) & 1u;   /* GICD_IGROUPR */
            /* GICD_IPRIORITYR: one byte per INTID, read as the aligned 32-bit word holding it */
            const uint32_t pri_word = read32(cookie, PIANO_CDSP_GIC_GICD, 0x400 + (id & ~3u));
            const uint32_t pri = (pri_word >> ((id & 3u) * 8)) & 0xffu;
            const uint64_t router = read64(cookie, PIANO_CDSP_GIC_GICD, 0x6000 + 8 * id);          /* GICD_IROUTER */
            out->first[out->listed++] =
                (PianoCdspGicPending){id, en, act, grp, pri, router, 1};
        }
    }
    /* The secure world's wait-queue line matters even when it is not pending. Its pending/active bits were just walked;
     * read the remaining state through the same aligned callbacks (IPRIORITYR's aligned word, IROUTER as one u64). */
    const unsigned id = PIANO_CDSP_GIC_WAITQ_INTID, w = id / 32, b = id % 32;
    const uint32_t pri_word = read32(cookie, PIANO_CDSP_GIC_GICD, 0x400 + (id & ~3u));
    out->wq = (PianoCdspGicPending){
        id,
        (read32(cookie, PIANO_CDSP_GIC_GICD, 0x100 + 4 * w) >> b) & 1u,
        (out->act[w - 1] >> b) & 1u,
        (read32(cookie, PIANO_CDSP_GIC_GICD, 0x080 + 4 * w) >> b) & 1u,
        (pri_word >> ((b & 3u) * 8)) & 0xffu,
        read64(cookie, PIANO_CDSP_GIC_GICD, 0x6000 + 8 * id),
        (out->pend[w - 1] >> b) & 1u,
    };
}

void piano_cdsp_gic_snapshot(PianoCdspGicRead32 read32, PianoCdspGicRead64 read64, void *cookie, unsigned cpu,
                             int have_gicd, int have_gicr, PianoCdspGicSnapshot *out)
{
    if (!out) return;
    *out = (PianoCdspGicSnapshot){0};
    piano_cdsp_gic_cpu(read32, cookie, cpu, have_gicr, out);
    piano_cdsp_gic_dist(read32, read64, cookie, have_gicd, out);
}

static size_t gic_format(char *buf, size_t size, const PianoCdspGicLine *line, const PianoCdspGicSnapshot *s,
                         int baseline)
{
    if (!buf || !size) return 0;
    buf[0] = 0;
    if (!line || !s) return 0;
    char pendWords[72] = "", actWords[72] = "", details[132] = "";
    size_t pl = 0, al = 0, dl = 0;
    for (unsigned w = 1; w <= 31; ++w) {
        const uint32_t pv = s->pend[w - 1], av = s->act[w - 1];
        if (pv && pl + 20 < sizeof pendWords)
            pl += (size_t)snprintf(pendWords + pl, sizeof pendWords - pl, "%sw%u=%08x", pl ? "," : "", w, pv);
        if (av && al + 20 < sizeof actWords)
            al += (size_t)snprintf(actWords + al, sizeof actWords - al, "%sw%u=%08x", al ? "," : "", w, av);
    }
    unsigned listed = 0;
    for (unsigned i = 0; i < s->listed && i < 4; ++i) {
        const PianoCdspGicPending *p = &s->first[i];
        if (listed >= 4 || dl + 34 >= sizeof details) continue;
        dl += (size_t)snprintf(details + dl, sizeof details - dl, "%s%u[e%u a%u g%u p%02x r%llx]", dl ? "," : "", p->id,
                               p->en, p->act, p->grp, p->pri, (unsigned long long)p->router);
        listed++;
    }
    unsigned top = (unsigned)(line->hppir1 & 0xffffffu);
    if (top >= 1020) {
        top = 1023;
        if (s->gicr_ok && s->gicr_pend) top = 31u - (unsigned)__builtin_clz(s->gicr_pend);
        else if (s->top_word) top = s->top_word_at * 32 + 31u - (unsigned)__builtin_clz(s->top_word);
    }
    char request[144] = "";
    if (!baseline)
        (void)snprintf(request, sizeof request, "resumes=%u calls=%u session=%#llx min_us=%u max_us=%u ",
                       line->resumes, line->calls, (unsigned long long)line->session, line->resume_min_us,
                       line->resume_max_us);
    char wq[96];
    if (s->gicd_ok)
        (void)snprintf(wq, sizeof wq, "wq%u=[e%u a%u p%u g%u p%02x r%llx]", s->wq.id, s->wq.en, s->wq.act,
                       s->wq.pend, s->wq.grp, s->wq.pri, (unsigned long long)s->wq.router);
    else
        (void)snprintf(wq, sizeof wq, "wq%u=unmapped", (unsigned)PIANO_CDSP_GIC_WAITQ_INTID);
    return (size_t)snprintf(buf, size,
        "smc: %s: %scpu=%u daif=%#llx I=%u ICC_PMR_EL1=%#llx "
        "ICC_HPPIR1_EL1=%u top=%u GICR_ISPENDR0=%#x GICR_ISACTIVER0=%#x GICR_ISENABLER0=%#x GICD_ISPENDR=%s%s GICD_ISACTIVER=%s%s "
        "pending=[%s%s] (id[e=GICD_ISENABLER a=active g=group p=priority r=GICD_IROUTER]) %s%s",
        baseline ? "gic baseline" : "stall", request, line->cpu,
        (unsigned long long)line->daif, (unsigned)((line->daif >> 7) & 1u), (unsigned long long)line->pmr,
        (unsigned)(line->hppir1 & 0xffffffu), top, s->gicr_ok ? s->gicr_pend : 0, s->gicr_ok ? s->gicr_act : 0,
        s->gicr_ok ? s->gicr_en : 0, pendWords[0] ? pendWords : (s->gicd_ok ? "0" : ""), s->gicd_ok ? "" : "unmapped",
        actWords[0] ? actWords : (s->gicd_ok ? "0" : ""), s->gicd_ok ? "" : "unmapped", details,
        s->pending > listed ? "+more" : "", wq, s->gicr_ok ? "" : " gicr=unmapped");
}

size_t piano_cdsp_gic_format(char *buf, size_t size, const PianoCdspGicLine *line, const PianoCdspGicSnapshot *s)
{
    return gic_format(buf, size, line, s, 0);
}

size_t piano_cdsp_gic_baseline_format(char *buf, size_t size, const PianoCdspGicLine *line,
                                      const PianoCdspGicSnapshot *s)
{
    return gic_format(buf, size, line, s, 1);
}
