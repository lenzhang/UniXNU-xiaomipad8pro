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

int piano_cdsp_sleeps_running(int up, int handed_over, int fatal, int glink_broken)
{
    return up && handed_over && !fatal && !glink_broken;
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

/* The report is packed token by token into lines of at most GIC_TOKEN_BUDGET bytes of fields; the line tag
 * ("smc: gic baseline P/N: " at most 25 bytes, 28 reserved) brings every formatted line to at most
 * PIANO_CDSP_GIC_LINE_MAX bytes, and PianoCdsp.cpp's "PianoCdsp: " prefix plus newline keeps the printed line within
 * PIANO_CDSP_GIC_CONSOLE_LINE_MAX (200) bytes. A token never splits across lines and no field is dropped: the pending
 * words and the detailed entries continue on further lines, and the pending SPIs beyond the detailed ones are the
 * explicit "(+N more)". */
enum { GIC_TOKEN_BUDGET = 160, GIC_TAG_RESERVE = 28, GIC_TOKEN_MAX = 128 };
_Static_assert(GIC_TOKEN_BUDGET + GIC_TAG_RESERVE <= PIANO_CDSP_GIC_LINE_MAX, "GIC line budget");

typedef struct {
    char *buf;
    size_t size;
    size_t total;
    const char *base;
    unsigned parts, total_parts;
    int emit;
    size_t line_len;
    char line[GIC_TOKEN_BUDGET + 1];
} GicPack;

static void gic_out(GicPack *p, const char *text, size_t bytes)
{
    if (!p->emit) return;
    for (size_t i = 0; i < bytes; ++i) {
        if (p->buf && p->total + 1 < p->size) p->buf[p->total] = text[i];
        p->total++;
    }
    if (p->buf && p->size) p->buf[p->total < p->size ? p->total : p->size - 1] = 0;
}

static void gic_flush(GicPack *p)
{
    if (!p->line_len) return;
    p->parts++;
    if (p->emit) {
        if (p->parts > 1) gic_out(p, "\n", 1);
        char tag[48];
        const int n = snprintf(tag, sizeof tag, "%s %u/%u: ", p->base, p->parts, p->total_parts);
        if (n > 0) gic_out(p, tag, (size_t)n < sizeof tag ? (size_t)n : sizeof tag - 1);
        gic_out(p, p->line, p->line_len);
    }
    p->line_len = 0;
}

static void gic_token(GicPack *p, const char *tok, size_t n)
{
    if (p->line_len && p->line_len + 1 + n > GIC_TOKEN_BUDGET) gic_flush(p);
    const size_t sep = p->line_len ? 1 : 0;
    if (p->emit) {
        size_t at = p->line_len;
        if (sep) p->line[at++] = ' ';
        for (size_t i = 0; i < n; ++i) p->line[at + i] = tok[i];
        p->line[at + n] = 0;
    }
    p->line_len += sep + n;
}

static void gic_words(GicPack *p, int gicd_ok, const char *label, const uint32_t *words)
{
    char tok[GIC_TOKEN_MAX];
    int n;
    if (!gicd_ok) {
        n = snprintf(tok, sizeof tok, "%s=unmapped", label);
        if (n > 0) gic_token(p, tok, (size_t)n);
        return;
    }
    unsigned last = 0;
    for (unsigned w = 1; w <= 31; ++w)
        if (words[w - 1]) last = w;
    if (!last) {
        n = snprintf(tok, sizeof tok, "%s=0", label);
        if (n > 0) gic_token(p, tok, (size_t)n);
        return;
    }
    int first = 1;
    for (unsigned w = 1; w <= 31; ++w) {
        if (!words[w - 1]) continue;
        if (first)
            n = snprintf(tok, sizeof tok, "%s=w%u=%08x%s", label, w, words[w - 1], w == last ? "" : ",");
        else
            n = snprintf(tok, sizeof tok, "w%u=%08x%s", w, words[w - 1], w == last ? "" : ",");
        if (n > 0) gic_token(p, tok, (size_t)n);
        first = 0;
    }
}

static void gic_emit(GicPack *p, const PianoCdspGicLine *line, const PianoCdspGicSnapshot *s, int baseline)
{
    char tok[GIC_TOKEN_MAX];
    int n;
    if (s->gicd_ok)
        n = snprintf(tok, sizeof tok, "wq%u=[e%u a%u p%u g%u p%02x r%llx]", s->wq.id, s->wq.en, s->wq.act,
                     s->wq.pend, s->wq.grp, s->wq.pri, (unsigned long long)s->wq.router);
    else
        n = snprintf(tok, sizeof tok, "wq%u=unmapped", (unsigned)PIANO_CDSP_GIC_WAITQ_INTID);
    if (n > 0) gic_token(p, tok, (size_t)n);
    if (!baseline) {
        n = snprintf(tok, sizeof tok, "resumes=%u", line->resumes);
        if (n > 0) gic_token(p, tok, (size_t)n);
        n = snprintf(tok, sizeof tok, "calls=%u", line->calls);
        if (n > 0) gic_token(p, tok, (size_t)n);
        n = snprintf(tok, sizeof tok, "session=%#llx", (unsigned long long)line->session);
        if (n > 0) gic_token(p, tok, (size_t)n);
        n = snprintf(tok, sizeof tok, "min_us=%u", line->resume_min_us);
        if (n > 0) gic_token(p, tok, (size_t)n);
        n = snprintf(tok, sizeof tok, "max_us=%u", line->resume_max_us);
        if (n > 0) gic_token(p, tok, (size_t)n);
    }
    unsigned top = (unsigned)(line->hppir1 & 0xffffffu);
    if (top >= 1020) {
        top = 1023;
        if (s->gicr_ok && s->gicr_pend) top = 31u - (unsigned)__builtin_clz(s->gicr_pend);
        else if (s->top_word) top = s->top_word_at * 32 + 31u - (unsigned)__builtin_clz(s->top_word);
    }
    n = snprintf(tok, sizeof tok, "cpu=%u", line->cpu);
    if (n > 0) gic_token(p, tok, (size_t)n);
    n = snprintf(tok, sizeof tok, "daif=%#llx", (unsigned long long)line->daif);
    if (n > 0) gic_token(p, tok, (size_t)n);
    n = snprintf(tok, sizeof tok, "I=%u", (unsigned)((line->daif >> 7) & 1u));
    if (n > 0) gic_token(p, tok, (size_t)n);
    n = snprintf(tok, sizeof tok, "ICC_PMR_EL1=%#llx", (unsigned long long)line->pmr);
    if (n > 0) gic_token(p, tok, (size_t)n);
    n = snprintf(tok, sizeof tok, "ICC_HPPIR1_EL1=%u", (unsigned)(line->hppir1 & 0xffffffu));
    if (n > 0) gic_token(p, tok, (size_t)n);
    n = snprintf(tok, sizeof tok, "top=%u", top);
    if (n > 0) gic_token(p, tok, (size_t)n);
    n = snprintf(tok, sizeof tok, "GICR_ISPENDR0=%#x", (unsigned)(s->gicr_ok ? s->gicr_pend : 0));
    if (n > 0) gic_token(p, tok, (size_t)n);
    n = snprintf(tok, sizeof tok, "GICR_ISACTIVER0=%#x", (unsigned)(s->gicr_ok ? s->gicr_act : 0));
    if (n > 0) gic_token(p, tok, (size_t)n);
    n = snprintf(tok, sizeof tok, "GICR_ISENABLER0=%#x", (unsigned)(s->gicr_ok ? s->gicr_en : 0));
    if (n > 0) gic_token(p, tok, (size_t)n);
    if (!s->gicr_ok) gic_token(p, "gicr=unmapped", 13);
    gic_words(p, s->gicd_ok, "GICD_ISPENDR", s->pend);
    gic_words(p, s->gicd_ok, "GICD_ISACTIVER", s->act);
    const unsigned listed = s->listed > 4 ? 4 : s->listed;
    if (!listed) {
        n = snprintf(tok, sizeof tok, "pending=%u[]", s->pending);
        if (n > 0) gic_token(p, tok, (size_t)n);
    } else {
        for (unsigned i = 0; i < listed; ++i) {
            const PianoCdspGicPending *q = &s->first[i];
            const char *close = i + 1 == listed ? "]" : ",";
            if (!i)
                n = snprintf(tok, sizeof tok, "pending=%u[%u[e%u a%u g%u p%02x r%llx]%s", s->pending, q->id, q->en,
                             q->act, q->grp, q->pri, (unsigned long long)q->router, close);
            else
                n = snprintf(tok, sizeof tok, "%u[e%u a%u g%u p%02x r%llx]%s", q->id, q->en, q->act, q->grp,
                             q->pri, (unsigned long long)q->router, close);
            if (n > 0) gic_token(p, tok, (size_t)n);
        }
    }
    if (s->pending > listed) {
        n = snprintf(tok, sizeof tok, "(+%u more)", s->pending - listed);
        if (n > 0) gic_token(p, tok, (size_t)n);
    }
    static const char legend[] = "(id[e=GICD_ISENABLER a=active g=group p=priority r=GICD_IROUTER])";
    gic_token(p, legend, sizeof legend - 1);
}

static size_t gic_format(char *buf, size_t size, const PianoCdspGicLine *line, const PianoCdspGicSnapshot *s,
                         int baseline)
{
    if (!buf || !size) return 0;
    buf[0] = 0;
    if (!line || !s) return 0;
    const char *base = baseline ? "smc: gic baseline" : "smc: stall";
    GicPack p = {0};
    p.base = base;
    gic_emit(&p, line, s, baseline);
    gic_flush(&p);
    p.buf = buf;
    p.size = size;
    p.total = 0;
    p.total_parts = p.parts;
    p.parts = 0;
    p.emit = 1;
    gic_emit(&p, line, s, baseline);
    gic_flush(&p);
    return p.total;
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

/* ---- the active-session DDR vote (PianoCdspPlan.h) ---- */
int piano_cdsp_bcm_aux(const uint8_t *aux, uint32_t len, uint32_t *unit, uint16_t *width, uint8_t *vcd)
{
    if (!aux || len < 8 || !unit || !width || !vcd) return -1;
    *unit = (uint32_t)aux[0] | (uint32_t)aux[1] << 8 | (uint32_t)aux[2] << 16 | (uint32_t)aux[3] << 24;
    *width = (uint16_t)((uint32_t)aux[4] | (uint32_t)aux[5] << 8);
    *vcd = aux[6];
    return 0;
}

static uint64_t ddr_divide(uint64_t value, uint32_t divisor)
{
    return value && value < divisor ? 1 : value / divisor;
}

uint32_t piano_cdsp_ddr_field(uint32_t kbps, uint16_t width, uint32_t unit, uint32_t buswidth)
{
    if (!kbps || !width || !unit || !buswidth) return 0;
    const uint64_t peak = ddr_divide((uint64_t)kbps * width, buswidth);
    const uint64_t vote = ddr_divide(peak * 1000, unit);
    return vote > PIANO_CDSP_DDR_VOTE_MASK ? PIANO_CDSP_DDR_VOTE_MASK : (uint32_t)vote;
}

int piano_cdsp_ddr_hot(int hot, int32_t milli_c, int valid)
{
    if (!valid) return hot != 0;
    if (milli_c >= PIANO_CDSP_THERMAL_HOT_MC) return 1;
    if (milli_c < PIANO_CDSP_THERMAL_WARM_MC) return 0;
    return hot != 0;
}

int piano_cdsp_ddr_wanted(uint32_t sessions, int suspended, int hot, int valid)
{
    return sessions > 0 && !suspended && valid && !hot;
}

/* Three BCM commands {SH0, MC0, ACV} in Linux bcm-voter.c's order (ascending VCD, stable for equal VCDs) with a commit
 * on the last of each VCD run. raw[0..2] hold SH0, MC0 and ACV valid/x/y bits (without the commit bit). */
static int ddr_words(const PianoCdspDdrBcms *b, const uint32_t raw[3], PianoCdspDdrWords *out)
{
    if (!b || !b->valid || !b->sh0_addr || !b->mc0_addr || !b->acv_addr || !out) return -1;
    if (b->sh0_addr == b->mc0_addr || b->sh0_addr == b->acv_addr || b->mc0_addr == b->acv_addr) return -1;
    const uint32_t addr[3] = {b->sh0_addr, b->mc0_addr, b->acv_addr};
    const uint32_t vcd[3] = {b->sh0_vcd, b->mc0_vcd, b->acv_vcd};
    unsigned order[3] = {0, 1, 2};
    for (unsigned i = 1; i < 3; ++i) {
        const unsigned pick = order[i];
        unsigned at = i;
        while (at && vcd[order[at - 1]] > vcd[pick]) {
            order[at] = order[at - 1];
            --at;
        }
        order[at] = pick;
    }
    out->count = 3;
    out->wait_mask = 0;
    for (unsigned pos = 0; pos < 3; ++pos) {
        const unsigned i = order[pos];
        const int commit = pos + 1 == 3 || vcd[i] != vcd[order[pos + 1]];
        out->cmd[pos].addr = addr[i];
        out->cmd[pos].data = (commit ? 1u << 30 : 0) | (raw[i] & 0x3fffffffu);
        if (commit) out->wait_mask |= 1u << pos;
    }
    return 0;
}

int piano_cdsp_ddr_active_words(const PianoCdspDdrBcms *b, PianoCdspDdrWords *out)
{
    if (!b || !b->sh0_unit || !b->sh0_width || !b->mc0_unit || !b->mc0_width) return -1;
    const uint32_t sh0_peak = piano_cdsp_ddr_field(PIANO_CDSP_DDR_PEAK_KBPS, b->sh0_width, b->sh0_unit,
                                                   PIANO_CDSP_DDR_SH_BUSWIDTH);
    const uint32_t mc0_peak = piano_cdsp_ddr_field(PIANO_CDSP_DDR_PEAK_KBPS, b->mc0_width, b->mc0_unit,
                                                   PIANO_CDSP_DDR_MC_BUSWIDTH);
    const uint32_t raw[3] = {(1u << 29) | sh0_peak, (1u << 29) | mc0_peak, (1u << 29) | 1u};
    return ddr_words(b, raw, out);
}

int piano_cdsp_ddr_action(int installed, uint32_t sessions, int suspended, int hot, int valid)
{
    const int want = piano_cdsp_ddr_wanted(sessions, suspended, hot, valid);
    if (want && installed != PIANO_CDSP_DDR_HELD) return PIANO_CDSP_DDR_APPLY;
    if (!want && installed != PIANO_CDSP_DDR_OFF) return PIANO_CDSP_DDR_RELEASE;
    return PIANO_CDSP_DDR_NOTHING;
}

int piano_cdsp_ddr_commit(int installed, int action, int ok)
{
    if (action == PIANO_CDSP_DDR_NOTHING) return installed;
    if (!ok) return PIANO_CDSP_DDR_UNCERTAIN;
    return action == PIANO_CDSP_DDR_APPLY ? PIANO_CDSP_DDR_HELD : PIANO_CDSP_DDR_OFF;
}
