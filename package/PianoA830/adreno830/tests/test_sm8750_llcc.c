/* SPDX-License-Identifier: MIT */
/* host-test: platform/sm8750/Sm8750Llcc.c */
/* Model of the SM8750 LLCC v6 as Linux llcc-qcom.c drives it: four banks behind three windows. A write to the
 * broadcast OR window reaches every bank, a read returns the OR of the banks; channel 0 answers the common status
 * (bank count). Slice (de)activation starts on ACT_CTRL written
 * with TRIG and then without it, completes after a configurable number of status polls (ACT_COMPLETE on each bank,
 * the state bits flip), and ACT_CLEAR drops ACT_COMPLETE. Any access outside the registers the sequence may touch
 * (AND accesses, writes to channel 0, other slices) aborts the test. Faults: failed reads,
 * writes the hypervisor ignores, banks that never complete, a state bit that never clears. The constants are checked
 * against A830Regs.h. */
#include "../platform/sm8750/Sm8750Llcc.h"
#include "../A830Regs.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond, ...)                                                                                       \
    do {                                                                                                       \
        if (!(cond)) {                                                                                         \
            fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond);                                    \
            fprintf(stderr, __VA_ARGS__);                                                                      \
            fputc('\n', stderr);                                                                               \
            abort();                                                                                           \
        }                                                                                                      \
    } while (0)

enum { Banks = 4, Slices = 64, MaxLog = 4096 };

typedef struct {
    unsigned block;
    uint32_t offset, value;
    int write;
} Access;

typedef struct {
    uint32_t attr[Banks][Slices][4];
    uint32_t wrs[Banks][2], wrs_cacheable[Banks][2], algo[Banks][8];
    uint32_t state[Banks][Slices];            /* bit0 active, bit1 deactive, bit4 act_complete */
    uint32_t ctrl[Slices];                    /* last ACT_CTRL value */
    int armed[Slices];                        /* TRIG seen, waiting for the TRIG-clear write */
    int pending[Slices];                      /* polls left until the operation completes, -1 none */
    uint32_t pending_opcode[Slices];
    uint32_t version, banks;
    int latency;                              /* OR status polls before completion */
    int timeout_slice;                        /* slice never sets ACT_COMPLETE on activation */
    int missing_active_slice;                 /* slice clears DEACTIVE without setting ACTIVE on activation */
    int stuck_deactivate_slice;               /* deactivation leaves the old state */
    uint32_t fail_write_once;
    uint32_t ignore_offset;                   /* OR writes to this offset are dropped by the hypervisor, 0 none */
    unsigned ignore_bank;                     /* ... on this bank only (Banks = every bank) */
    uint32_t fail_read_block, fail_read_offset;   /* read that fails, offset 0 = none */
    unsigned fail_read_skip, fail_read_count;     /* skip N matching reads before failing; count 0 = fail every time */
    uint32_t rewrite_offset, rewrite_value;       /* OR reads of this ALGO offset report rewrite_value ... */
    unsigned rewrite_skip;                        /* ... once this many reads were served the stored value */
    unsigned delays, surveyed;
    Access log[MaxLog];
    unsigned count;
} Model;

static Model g;
static Sm8750Llcc llcc;   /* the board's object: static storage, zero until the first probe */
static int cpuss_test;
static int cpuss_island_update;
static unsigned cpuss_lines;
static char cpuss_log[4][160];

static void log_access(unsigned block, uint32_t offset, uint32_t value, int write)
{
    CHECK(g.count < MaxLog, "access log full");
    g.log[g.count++] = (Access){block, offset, value, write};
}

/* Which register an OR/AND offset names: kind 0..3 ATTR0..3, 4 WRS_EN, 5 WRS_CACHEABLE_EN, 6 ACT_CTRL, 7 STATUS,
 * 8 ACT_CLEAR, 9 COMMON_HW_INFO; -1 anything else. */
static int decode(uint32_t offset, uint32_t *slice)
{
    *slice = 0;
    if (offset == Sm8750LlccCommonHwInfo)
        return 9;
    if (offset >= Sm8750LlccAttr0Base && offset < Sm8750LlccAttr0Base + Slices * Sm8750LlccAttrStride) {
        const uint32_t rel = offset - Sm8750LlccAttr0Base;
        *slice = rel / Sm8750LlccAttrStride;
        switch (rel % Sm8750LlccAttrStride) {
        case 0x0: return 0;
        case 0x8: return 1;
        case 0x10: return 2;
        case 0x14: return 3;
        default: return -1;
        }
    }
    if (offset == Sm8750LlccWrsEn || offset == Sm8750LlccWrsEn + 4) {
        *slice = (offset - Sm8750LlccWrsEn) / 4;
        return 4;
    }
    if (offset == Sm8750LlccWrsCacheableEn || offset == Sm8750LlccWrsCacheableEn + 4) {
        *slice = (offset - Sm8750LlccWrsCacheableEn) / 4;
        return 5;
    }
    if (offset >= Sm8750LlccStaleEn && offset <= Sm8750LlccAlloc3 && offset % 8 == 0) {
        *slice = (offset - Sm8750LlccStaleEn) / 8;
        return 10;
    }
    if (offset < Slices * Sm8750LlccActCtrlStride) {
        *slice = offset / Sm8750LlccActCtrlStride;
        switch (offset % Sm8750LlccActCtrlStride) {
        case 0: return 6;
        case 4: return 7;
        case 8: return 8;
        default: return -1;
        }
    }
    return -1;
}

static uint32_t bank_value(unsigned b, int kind, uint32_t slice)
{
    switch (kind) {
    case 0: case 1: case 2: case 3: return g.attr[b][slice][kind];
    case 4: return g.wrs[b][slice];
    case 5: return g.wrs_cacheable[b][slice];
    case 7: return g.state[b][slice];
    case 9: return g.version;
    case 10: return g.algo[b][slice];
    default: return 0;
    }
}

/* An operation in flight completes once STATUS has been polled `latency` times. */
static void advance(uint32_t s)
{
    if (g.pending[s] < 0)
        return;
    if (g.pending[s] > 0) {
        g.pending[s]--;
        return;
    }
    g.pending[s] = -1;
    const int activate = g.pending_opcode[s] == Sm8750LlccOpcodeActivate;
    for (unsigned b = 0; b < g.banks; b++) {
        if (!activate || (int)s != g.timeout_slice)
            g.state[b][s] |= Sm8750LlccStatusActComplete;
        if (!activate && (int)s == g.stuck_deactivate_slice)
            continue;
        const uint32_t state = activate ? Sm8750LlccStatusActive : Sm8750LlccStatusDeactive;
        g.state[b][s] = (g.state[b][s] & Sm8750LlccStatusActComplete) |
                        (activate && (int)s == g.missing_active_slice ? 0 : state);
    }
}

static int model_read(void *cookie, unsigned block, uint32_t offset, uint32_t *value)
{
    (void)cookie;
    CHECK(block < Sm8750LlccBlocks && block != Sm8750LlccBroadcastAnd && !(offset & 3),
          "read block %u offset %#x", block, offset);
    if (cpuss_test) {
        CHECK(block == Sm8750LlccBroadcastOr, "CPUSS read outside the OR window");
        if (offset == 0x1004)
            CHECK(cpuss_lines && !strcmp(cpuss_log[0], "llcc-cpuss PRE read trp_status_pa=0x26801004\n"),
                  "console marker before the first SCID 1 status read");
    }
    log_access(block, offset, 0, 0);
    if (g.fail_read_offset && block == g.fail_read_block && offset == g.fail_read_offset) {
        if (g.fail_read_skip)
            g.fail_read_skip--;
        else {
            if (g.fail_read_count && --g.fail_read_count == 0)
                g.fail_read_offset = 0;
            return -1;
        }
    }
    if (block == Sm8750LlccChannel0) {
        if (offset == Sm8750LlccCommonStatus0) {
            *value = g.banks << 28 | 0x00a5;
            return 0;
        }
        uint32_t slice;
        const int kind = decode(offset, &slice);
        CHECK(kind == 7, "channel 0 read of %#x", offset);
        *value = bank_value(0, kind, slice);
        return 0;
    }
    uint32_t slice;
    const int kind = decode(offset, &slice);
    CHECK(kind >= 0 && kind != 6 && kind != 8, "read of %#x", offset);
    if (kind == 9) {                  /* common register: one value, whatever the bank count says */
        *value = g.version;
        return 0;
    }
    if (kind == 7)
        advance(slice);
    uint32_t v = 0;
    for (unsigned b = 0; b < g.banks; b++)
        v |= bank_value(b, kind, slice);
    if (kind == 10 && offset == g.rewrite_offset) {   /* firmware changes the word after the pre snapshot */
        if (g.rewrite_skip)
            g.rewrite_skip--;
        else
            v = g.rewrite_value;
    }
    *value = v;
    return 0;
}

/* board/PianoA830.cpp gpuLlccRead, the sysctl readback's only read path: it never maps the broadcast-AND window (its first load
 * aborted pad2, REA-llcc-readback-crash-1214); an AND-view request is served from the OR word. The model is the hardware: the
 * readback must never bring it an AND-window access, not even when a served read is made to fail. */
static unsigned g_servedFromOr, g_failServedOffset;
static int readback_read(void *cookie, unsigned block, uint32_t offset, uint32_t *value)
{
    const unsigned served = Sm8750LlccReadbackBlock(block);
    if (served == block)
        return model_read(cookie, block, offset, value);
    g_servedFromOr++;
    return offset == g_failServedOffset ? -1 : model_read(cookie, served, offset, value);
}

static uint64_t access_pa(const Access *a)
{
    static const uint64_t bases[] = {Sm8750LlccChannel0Phys, Sm8750LlccBroadcastOrPhys, Sm8750LlccBroadcastAndPhys};
    return bases[a->block] + a->offset;
}

static int model_write(void *cookie, unsigned block, uint32_t offset, uint32_t value)
{
    (void)cookie;
    CHECK(block == Sm8750LlccBroadcastOr, "write to block %u offset %#x (only the broadcast OR window)", block, offset);
    log_access(block, offset, value, 1);
    uint32_t slice;
    const int kind = decode(offset, &slice);
    CHECK(g.surveyed && kind >= 0 && kind != 7 && (kind < 9 || kind == 10), "write of %#x", offset);
    if (offset == g.fail_write_once) {
        g.fail_write_once = 0;
        return -1;
    }
    if (kind == 6) {
        CHECK(cpuss_test ? slice == 1 && (value == 3 || value == 2) :
              slice == Sm8750LlccSliceGpu || slice == Sm8750LlccSliceGpuHtw, "ACT_CTRL of slice %u", slice);
        if (value & Sm8750LlccActTrig) {
            g.armed[slice] = 1;
        } else {
            CHECK(g.armed[slice] && (g.ctrl[slice] & ~(uint32_t)Sm8750LlccActTrig) == value, "trigger sequence of slice %u",
                  slice);
            g.armed[slice] = 0;
            g.pending[slice] = g.latency;
            g.pending_opcode[slice] = value;
        }
        g.ctrl[slice] = value;
        return 0;
    }
    if (kind == 8) {
        CHECK(value == Sm8750LlccActClear, "ACT_CLEAR value %#x", value);
        for (unsigned b = 0; b < g.banks; b++)
            g.state[b][slice] &= ~(uint32_t)Sm8750LlccStatusActComplete;
        return 0;
    }
    if (kind <= 3)
        CHECK(cpuss_test ? slice == 1 : slice == Sm8750LlccSliceGpu || slice == Sm8750LlccSliceGpuHtw,
              "attribute write to slice %u", slice);
    for (unsigned b = 0; b < g.banks; b++) {
        if (offset == g.ignore_offset && (g.ignore_bank == Banks || g.ignore_bank == b))
            continue;
        switch (kind) {
        case 0: case 1: case 2: case 3: g.attr[b][slice][kind] = value; break;
        case 4: g.wrs[b][slice] = value; break;
        case 5: g.wrs_cacheable[b][slice] = value; break;
        case 10: g.algo[b][slice] = value; break;
        default: break;
        }
    }
    return 0;
}

static int model_delay(void *cookie, unsigned us)
{
    (void)cookie;
    CHECK(us == 1, "delay of %u us", us);
    g.delays++;
    return 0;
}

static void model_surveyed(void *cookie, const Sm8750Llcc *record)
{
    (void)cookie;
    CHECK(record->version == 0x06000000 && record->banks == 4, "survey follows identity gate");
    CHECK(record->pre.shared[Sm8750LlccSharedAlloc3].any ==
          (g.algo[0][7] | g.algo[1][7] | g.algo[2][7] | g.algo[3][7]), "pre-write ALLOC3 evidence");
    g.surveyed++;
}

static const Sm8750LlccIo io = {NULL, model_read, model_write, model_delay, model_surveyed};

static void reset_model(void)
{
    memset(&g, 0, sizeof(g));
    memset(&llcc, 0, sizeof(llcc));
    g.version = 0x06000000;
    g.banks = Banks;
    g.latency = 2;
    g.timeout_slice = g.missing_active_slice = g.stuck_deactivate_slice = -1;
    g_servedFromOr = g_failServedOffset = 0;
    cpuss_test = 0;
    cpuss_island_update = 0;
    cpuss_lines = 0;
    for (unsigned s = 0; s < Slices; s++) {
        g.pending[s] = -1;
        for (unsigned b = 0; b < Banks; b++)
            g.state[b][s] = Sm8750LlccStatusDeactive;
    }
}

static unsigned writes_to(uint32_t offset)
{
    unsigned n = 0;
    for (unsigned i = 0; i < g.count; i++)
        n += g.log[i].write && g.log[i].offset == offset;
    return n;
}

static int first_index(unsigned block, uint32_t offset, int write)
{
    for (unsigned i = 0; i < g.count; i++)
        if (g.log[i].block == block && g.log[i].offset == offset && g.log[i].write == write)
            return (int)i;
    return -1;
}

static void check_slice_attrs(uint32_t s, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3)
{
    for (unsigned b = 0; b < g.banks; b++)
        CHECK(g.attr[b][s][0] == a0 && g.attr[b][s][1] == a1 && g.attr[b][s][2] == a2 && g.attr[b][s][3] == a3,
              "slice %u bank %u attributes %#x %#x %#x %#x", s, b, g.attr[b][s][0], g.attr[b][s][1], g.attr[b][s][2],
              g.attr[b][s][3]);
}

static void check_no_writes(void)
{
    for (unsigned i = 0; i < g.count; i++)
        CHECK(!g.log[i].write, "write before policy validation: %#x", g.log[i].offset);
}

/* No access of the log lies in the broadcast-AND window (0x26c00000, 2 MiB), as a block or as a physical address. */
static void check_no_and_window(void)
{
    for (unsigned i = 0; i < g.count; i++) {
        const uint64_t pa = access_pa(&g.log[i]);
        CHECK(g.log[i].block != Sm8750LlccBroadcastAnd, "the model was read through the AND block at %#x", g.log[i].offset);
        CHECK(pa < Sm8750LlccBroadcastAndPhys || pa >= Sm8750LlccBroadcastAndPhys + Sm8750LlccWindowBytes,
              "broadcast-AND window access at %#llx", (unsigned long long)pa);
    }
}

/* Every surveyed word carries only the broadcast-OR view (`valid == 1`, `all == 0`). */
static void check_or_only(const Sm8750LlccSnapshot *s)
{
    for (unsigned i = 0; i < 2; i++) {
        const Sm8750LlccWord *words[5] = {&s->trp[i], &s->attr[i][0], &s->attr[i][1], &s->attr[i][2], &s->attr[i][3]};
        for (unsigned w = 0; w < 5; w++)
            CHECK(words[w]->valid == 1 && words[w]->all == 0, "slice %u word %u: OR %#x AND %#x valid %u", i, w,
                  words[w]->any, words[w]->all, words[w]->valid);
    }
    for (unsigned i = 0; i < Sm8750LlccSharedCount; i++)
        CHECK(s->shared[i].valid == 1 && s->shared[i].all == 0, "shared word %u: OR %#x AND %#x valid %u", i,
              s->shared[i].any, s->shared[i].all, s->shared[i].valid);
}

/* Every ATTR/WRS configuration write precedes the first ACT_CTRL write, and slice 9 activates before slice 11. */
static void check_attr_before_act(void)
{
    const int first_ctrl9 = first_index(Sm8750LlccBroadcastOr, 0x9000, 1);
    const int first_ctrl11 = first_index(Sm8750LlccBroadcastOr, 0xb000, 1);
    CHECK(first_ctrl9 >= 0 && first_ctrl11 > first_ctrl9, "ACT_CTRL order: ctrl9=%d ctrl11=%d", first_ctrl9, first_ctrl11);
    unsigned attr_writes = 0;
    for (unsigned i = 0; i < g.count; i++) {
        if (!g.log[i].write)
            continue;
        uint32_t slice;
        const int kind = decode(g.log[i].offset, &slice);
        if (kind >= 0 && kind <= 5) {
            CHECK((int)i < first_ctrl9, "config write kind=%d offset=%#x at %u not before first ACT_CTRL at %d",
                  kind, g.log[i].offset, i, first_ctrl9);
            attr_writes += kind <= 3;
        }
    }
    CHECK(attr_writes > 0, "expected attribute writes before ACT");
}

static void check_inactive(void)
{
    for (unsigned b = 0; b < Banks; b++)
        CHECK(g.state[b][9] == Sm8750LlccStatusDeactive && g.state[b][11] == Sm8750LlccStatusDeactive,
              "bank %u has an active or pending vote", b);
    CHECK(!llcc.owned && !llcc.active && !llcc.unknown && Sm8750LlccGpuScid(&llcc) == -1, "software agrees");
}

static void record_cpuss_log(const char *format, ...)
{
    CHECK(cpuss_lines < sizeof(cpuss_log) / sizeof(cpuss_log[0]), "extra CPUSS line");
    va_list args;
    va_start(args, format);
    const int len = vsnprintf(cpuss_log[cpuss_lines], sizeof(cpuss_log[0]), format, args);
    va_end(args);
    CHECK(len > 0 && (size_t)len < sizeof(cpuss_log[0]), "complete CPUSS line");
    if (!strncmp(cpuss_log[cpuss_lines], "llcc-cpuss PRE trp_status=", 25)) {
        static const uint32_t reads[] = {
            0x64000, 0x1004, 0x41040, 0x41048, 0x41050, 0x41054, 0x42080, 0x42088,
            0x42008, 0x42010, 0x42018, 0x42020, 0x42028, 0x42030, 0x42038, 0x42040,
        };
        CHECK(cpuss_lines == 1 && g.count == sizeof(reads) / sizeof(reads[0]), "PRE reads");
        for (unsigned i = 0; i < g.count; i++)
            CHECK(!g.log[i].write && g.log[i].offset == reads[i], "PRE read order index %u", i);
        g.surveyed++;
        if (cpuss_island_update)
            for (unsigned b = 0; b < Banks; b++)
                g.algo[b][7] &= ~(1u << 12);
    }
    cpuss_lines++;
}

static void test_cpuss(void)
{
    const uint32_t other = (1u << 9) | (1u << 12);
    const uint32_t cpuss_bit = 2;
    Sm8750LlccCpuss state;
    reset_model();
    cpuss_test = 1;
    cpuss_island_update = 1;
    for (unsigned b = 0; b < Banks; b++) {
        g.attr[b][1][0] = 0xaa;
        g.wrs[b][0] = other;
        g.wrs_cacheable[b][0] = other | cpuss_bit;
        for (unsigned i = 0; i < 8; i++)
            g.algo[b][i] = other | cpuss_bit;
    }
    Sm8750LlccEnableCpuss(&io, &state, record_cpuss_log);
    CHECK(state.result == Sm8750LlccCpussOk && state.trp_status == 1 && state.wrs == other && state.algo == 0,
          "activated state, CPUSS write-allocate off");
    CHECK(cpuss_lines == 3 && !strcmp(cpuss_log[1], "llcc-cpuss PRE trp_status=0x00000002 attr0=0x000000aa "
          "attr1=0x00000000 attr2=0x00000000 attr3=0x00000000 wrs=0x00001200 algo=0x000000ff\n") &&
          !strcmp(cpuss_log[2], "llcc-cpuss POST trp_status=0x00000001 wrs=0x00001200 result=ok\n"), "exact boot evidence");
    static const uint32_t writes[][2] = {
        {0x41040, 0}, {0x41048, 0xffffffffu}, {0x41050, 0x1000}, {0x41054, 0x5000},
        {0x42088, 0x1200},   /* WRS_EN already has the CPUSS bit clear: no write */
        {0x42008, 0x1200}, {0x42010, 0x1200}, {0x42018, 0x1200}, {0x42020, 0x1200},
        {0x42028, 0x1200}, {0x42030, 0x1200}, {0x42038, 0x1200}, {0x42040, 0x0200},
        {0x1000, 3}, {0x1000, 2}, {0x1008, 1},
    };
    unsigned index = 0;
    for (unsigned i = 0; i < g.count; i++) {
        if (!g.log[i].write)
            continue;
        CHECK(index < sizeof(writes) / sizeof(writes[0]) && g.log[i].offset == writes[index][0] &&
              g.log[i].value == writes[index][1], "CPUSS write %u: offset %#x, value %#x", index, g.log[i].offset, g.log[i].value);
        if (g.log[i].offset == 0x1008)
            CHECK(i > 0 && !g.log[i-1].write && g.log[i-1].offset == 0x1004, "poll before ACT_CLEAR");
        index++;
    }
    CHECK(index == sizeof(writes) / sizeof(writes[0]) && g.delays == 2, "trigger and bounded OR poll");
    check_slice_attrs(1, 0, 0xffffffffu, 0x1000, 0x5000);

    /* Use the same WRS setter as the sysctl. A GPU change since boot must survive the RMW. */
    for (unsigned b = 0; b < Banks; b++)
        g.wrs[b][0] |= 1u << 11;
    for (int enable = 1; enable >= 0; enable--) {
        g.count = 0;
        const uint32_t before = g.wrs[0][0];
        CHECK(Sm8750LlccSetCpussWrs(&io, &state, enable) == Sm8750LlccOk && g.count == 3 &&
              !g.log[0].write && g.log[1].write && !g.log[2].write, "one WRS RMW plus readback");
        for (unsigned i = 0; i < g.count; i++)
            CHECK(g.log[i].offset == 0x42080, "runtime only touches WRS");
        CHECK((state.wrs ^ before) == cpuss_bit && !!(state.wrs & cpuss_bit) == enable && state.trp_status == 1,
              "only CPUSS WRS bit changed");
    }
    g.count = 0;
    CHECK(Sm8750LlccSetCpussWrs(&io, &state, 0) == Sm8750LlccOk && g.count == 1, "idempotent runtime write");
    CHECK(Sm8750LlccSetCpussWrs(&io, &state, 2) == Sm8750LlccArgument && g.count == 1, "invalid runtime value");

    for (unsigned enabled = 0; enabled <= 1; enabled++) {
        reset_model();
        cpuss_test = 1;
        for (unsigned b = 0; b < Banks; b++) {
            g.state[b][1] = Sm8750LlccStatusActive;
            g.attr[b][1][0] = 19;
            g.algo[b][7] = cpuss_bit;
            g.wrs[b][0] = other | (enabled * cpuss_bit);
        }
        Sm8750LlccEnableCpuss(&io, &state, record_cpuss_log);
        CHECK(state.result == Sm8750LlccCpussFirmwareActive && state.attr[0] == 19 && state.algo == 0x80 && cpuss_lines == 4,
              "firmware state preserved");
        CHECK(!strcmp(cpuss_log[2], enabled ? "llcc-cpuss firmware-active wrs=0x00001202->0x00001200\n" :
              "llcc-cpuss firmware-active wrs=0x00001200->0x00001200\n") &&
              !strcmp(cpuss_log[3], "llcc-cpuss POST trp_status=0x00000001 wrs=0x00001200 result=firmware-active\n"),
              "firmware evidence");
        for (unsigned i = 0; i < g.count; i++)
            CHECK(!g.log[i].write || (g.log[i].offset == 0x42080 && g.log[i].value == other), "firmware WRS only");
        CHECK(writes_to(0x42080) == enabled && g.delays == 0, "firmware activation untouched");
    }

    reset_model();
    cpuss_test = 1;
    g.timeout_slice = 1;
    Sm8750LlccEnableCpuss(&io, &state, record_cpuss_log);
    CHECK(state.result == Sm8750LlccCpussTimeout && g.delays == Sm8750LlccPollUs && writes_to(0x1000) == 2 && !writes_to(0x1008) &&
          cpuss_lines == 3 && !strcmp(cpuss_log[2], "llcc-cpuss POST trp_status=0x00000001 wrs=0x00000000 result=timeout\n"),
          "timeout logged once without a retry");
    g.count = 0;
    CHECK(Sm8750LlccSetCpussWrs(&io, &state, 0) == Sm8750LlccPolicy && g.count == 0, "runtime waits for proven activation");

    reset_model();
    cpuss_test = 1;
    g.ignore_offset = 0x41054;
    g.ignore_bank = Banks;
    Sm8750LlccEnableCpuss(&io, &state, record_cpuss_log);
    CHECK(state.result == Sm8750LlccCpussMismatch && !writes_to(0x1000) && writes_to(0x41054) == 1 &&
          cpuss_lines == 3 && !strcmp(cpuss_log[2], "llcc-cpuss POST trp_status=0x00000002 wrs=0x00000000 result=mismatch\n"),
          "attribute mismatch stops before activation");

    reset_model();
    cpuss_test = 1;
    g.version = 0x05000000;
    Sm8750LlccEnableCpuss(&io, &state, record_cpuss_log);
    CHECK(g.count == 1 && !g.log[0].write && state.result == Sm8750LlccCpussMismatch && cpuss_lines == 1, "v6 gate");
}

/* Pre-ADSP contract only. There is no Piano early SMMU port. An explicit
 * fake acknowledgement stands in for it, with no speculative bus access.
 * Use the real CPU and GPU transactions on the existing memory backend. */
static int before_adsp(int adsp_started, int translation_ready)
{
    if (adsp_started)
        return 0;
    Sm8750LlccCpuss state;
    cpuss_test = 1;
    Sm8750LlccEnableCpuss(&io, &state, record_cpuss_log);
    cpuss_test = 0;
    if (state.result != Sm8750LlccCpussOk && state.result != Sm8750LlccCpussFirmwareActive)
        return 0;
    CHECK(!(state.wrs & 2), "CPU allocation policy preserved");
    if (!translation_ready)
        return 0;
    return Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccOk && Sm8750LlccGpuScid(&llcc) == 9;
}

static void test_early_order(void)
{
    reset_model();
    CHECK(!before_adsp(1, 1) && !g.count, "too late for slice configuration");
    reset_model();
    g.timeout_slice = 1;
    CHECK(!before_adsp(0, 1) && !writes_to(0x9000), "CPU timeout stops GPU activation");
    check_no_and_window();
    reset_model();
    CHECK(!before_adsp(0, 0) && writes_to(0x1000) && !writes_to(0x9000) && !llcc.ready,
          "no translation confirmation, no GPU route");
    check_no_and_window();
    reset_model();
    g.timeout_slice = 11;
    CHECK(!before_adsp(0, 1) && !llcc.owned && Sm8750LlccGpuScid(&llcc) == -1,
          "GPU HTW timeout rolls back the pair");
    check_no_and_window();
    reset_model();
    CHECK(before_adsp(0, 1), "model complete before ADSP");
    const int cpu = first_index(Sm8750LlccBroadcastOr, 0x1008, 1);
    const int gpu = first_index(Sm8750LlccBroadcastOr, 0x9000, 1);
    const int htw = first_index(Sm8750LlccBroadcastOr, 0xb000, 1);
    CHECK(cpu >= 0 && cpu < gpu && gpu < htw, "CPU confirmation precedes GPU and HTW");
    for (unsigned b = 0; b < Banks; ++b)
        CHECK(!(g.wrs[b][0] & 2), "no CPU write-allocate after GPU setup");
    check_no_and_window();
    puts("PASS: pre-ADSP model only, CPU, synthetic translation acknowledgement, GPU pair and rollback");
}

int main(void)
{
    const uint32_t ctrl9 = 0x9000, ctrl11 = 0xb000;
    const uint32_t gpu_bit = 1u << 9, island_bit = 1u << 12;
    const uint32_t offsets[] = {Sm8750LlccAttr0Base, Sm8750LlccAttr1Base, Sm8750LlccAttr2Base, Sm8750LlccAttr3Base};

    CHECK(Sm8750LlccChannel0Phys == SM8750_LLCC0_PHYS && Sm8750LlccBroadcastOrPhys == SM8750_LLCC_BCAST_OR_PHYS &&
          Sm8750LlccBroadcastAndPhys == SM8750_LLCC_BCAST_AND_PHYS && Sm8750LlccWindowBytes == SM8750_LLCC_WINDOW_BYTES &&
          Sm8750LlccCommonHwInfo == SM8750_LLCC_V6_COMMON_HW_INFO && Sm8750LlccCommonStatus0 == SM8750_LLCC_V6_COMMON_STATUS0 &&
          Sm8750LlccAttr0Base + 64u * 9 == SM8750_LLCC_V6_ATTR0(9) && Sm8750LlccAttr1Base + 64u * 9 == SM8750_LLCC_V6_ATTR1(9) &&
          Sm8750LlccAttr2Base + 64u * 11 == SM8750_LLCC_V6_ATTR2(11) &&
          Sm8750LlccAttr3Base + 64u * 11 == SM8750_LLCC_V6_ATTR3(11) && Sm8750LlccWrsEn == SM8750_LLCC_V6_WRS_EN &&
          Sm8750LlccWrsCacheableEn == SM8750_LLCC_V6_WRS_CACHEABLE_EN, "SM8750 LLCC offsets");

    const uint32_t wrong_versions[] = {0u, 0x05000000, 0x07000000, 0xffffffffu};
    for (unsigned i = 0; i < sizeof(wrong_versions) / sizeof(wrong_versions[0]); i++) {
        reset_model();
        g.version = wrong_versions[i];
        CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccUnsupported && llcc.version == g.version &&
              llcc.trace.step == Sm8750LlccStepVersion && g.count == 1, "unsupported register layout");
        check_no_and_window();
    }

    const Sm8750LlccIo read_only = {0, readback_read, 0, 0, 0};
    /* REA-llcc-readback-crash-1214 §8, the safe set by physical address, in InspectGpu's read order: the 22 Linux-read words,
     * channel 0 and broadcast OR only. InspectGpu reads each word once (22 loads, 0 AND requests). */
    static const uint64_t safe_pa[] = {
        0x26864000, 0x2486400c, 0x26809004,
        0x26841240, 0x26841248, 0x26841250, 0x26841254, 0x2680b004, 0x268412c0, 0x268412c8, 0x268412d0, 0x268412d4,
        0x26842080, 0x26842088, 0x26842040, 0x26842008, 0x26842010, 0x26842018, 0x26842020, 0x26842028, 0x26842030, 0x26842038,
    };
    const unsigned safe_count = sizeof(safe_pa) / sizeof(safe_pa[0]);
    reset_model();
    g.version = 0x06010001;
    CHECK(Sm8750LlccInspectGpu(&read_only, &llcc) == Sm8750LlccOk && llcc.banks == Banks &&
          llcc.version == g.version && g.count == safe_count && !g.delays && !llcc.owned && !llcc.ready &&
          Sm8750LlccGpuScid(&llcc) == -1, "v6 readback is evidence only");
    check_no_writes();
    check_no_and_window();
    check_or_only(&llcc.pre);
    CHECK(safe_count == 22 && g_servedFromOr == 0, "InspectGpu never requests the AND view: %u", g_servedFromOr);
    CHECK(access_pa(&g.log[0]) == safe_pa[0] && access_pa(&g.log[1]) == safe_pa[1], "identity words first: %#llx %#llx",
          (unsigned long long)access_pa(&g.log[0]), (unsigned long long)access_pa(&g.log[1]));
    for (unsigned k = 2; k < safe_count; k++) {
        const Access *direct = &g.log[k];
        CHECK(direct->block == Sm8750LlccBroadcastOr && access_pa(direct) == safe_pa[k],
              "word %u: block %u pa %#llx, expected %#llx", k, direct->block, (unsigned long long)access_pa(direct),
              (unsigned long long)safe_pa[k]);
        uint32_t slice;
        const int kind = decode(direct->offset, &slice);
        CHECK(kind == 4 || kind == 5 || kind == 10 || ((kind < 4 || kind == 7) && (slice == 9 || slice == 11)),
              "no SCID12, ACT_CTRL or ACT_CLEAR access");
    }
    /* (a) Any pre value of the non-WRS shared words is accepted before configure: the GPU ALGO bits are replacement-
     * policy bits, not a memory hazard (owner rule 12-10). InspectGpu must still write nothing. 0xffffeffd (bits 9 and
     * 11 set, firmware skew) and 0xffffefff (bit 12 only) both pass. */
    reset_model();
    for (unsigned b = 0; b < Banks; b++)
        g.algo[b][7] = 0xffffefffu;  /* Mode 4 clears only SCID12. GPU bits remain unqualified. */
    CHECK(Sm8750LlccInspectGpu(&read_only, &llcc) == Sm8750LlccOk && llcc.pre.shared[Sm8750LlccSharedAlloc3].any ==
          0xffffefffu && llcc.pre.shared[Sm8750LlccSharedAlloc3].valid == 1 && !llcc.ready, "mode-4 ALLOC3 witness");
    check_no_writes();
    check_no_and_window();
    reset_model();
    for (unsigned b = 0; b < Banks; b++)
        g.algo[b][7] = 0xffffeffdu;  /* Firmware leaves GPU bits 9 and 11 set (board 20261215 evidence). */
    CHECK(Sm8750LlccInspectGpu(&read_only, &llcc) == Sm8750LlccOk && llcc.pre.shared[Sm8750LlccSharedAlloc3].any ==
          0xffffeffdu && llcc.pre.shared[Sm8750LlccSharedAlloc3].valid == 1 && !llcc.ready, "firmware GPU ALGO bits");
    check_no_writes();
    check_no_and_window();
    reset_model();
    g.fail_read_block = Sm8750LlccBroadcastOr;
    g.fail_read_offset = ctrl11 + Sm8750LlccStatusOffset;
    CHECK(Sm8750LlccInspectGpu(&read_only, &llcc) == Sm8750LlccIoError && llcc.trace.block == Sm8750LlccBroadcastOr &&
          llcc.trace.offset == g.fail_read_offset && llcc.pre.trp[1].valid == 0 && !llcc.ready, "exact failed readback");
    check_no_writes();
    check_no_and_window();
    /* Board readback guard: Sm8750LlccReadbackBlock still redirects an AND request to OR and keeps the model AND-free. */
    reset_model();
    uint32_t ch_status = 0;
    CHECK(Sm8750LlccReadbackBlock(Sm8750LlccChannel0) == Sm8750LlccChannel0 &&
          Sm8750LlccReadbackBlock(Sm8750LlccBroadcastOr) == Sm8750LlccBroadcastOr &&
          Sm8750LlccReadbackBlock(Sm8750LlccBroadcastAnd) == Sm8750LlccBroadcastOr, "readback block guard");
    CHECK(readback_read(NULL, Sm8750LlccBroadcastAnd, ctrl11 + Sm8750LlccStatusOffset, &ch_status) == 0 &&
          ch_status == Sm8750LlccStatusDeactive && g_servedFromOr == 1, "board guard serves AND from OR");
    g_failServedOffset = ctrl11 + Sm8750LlccStatusOffset;
    CHECK(readback_read(NULL, Sm8750LlccBroadcastAnd, g_failServedOffset, &ch_status) == -1 && g_servedFromOr == 2,
          "board guard fails closed without touching AND");
    /* Channel 0 answers bank-0 TRP_STATUS so the per-bank route stays testable in the model. */
    g.state[0][9] = Sm8750LlccStatusActive;
    CHECK(model_read(NULL, Sm8750LlccChannel0, ctrl9 + Sm8750LlccStatusOffset, &ch_status) == 0 &&
          ch_status == Sm8750LlccStatusActive, "channel 0 per-bank TRP_STATUS");
    check_no_writes();
    check_no_and_window();

    reset_model();
    for (unsigned b = 0; b < Banks; b++)
        g.wrs[b][0] = gpu_bit;
    g.wrs[0][0] |= island_bit;
    g.algo[0][7] = 1u << 30;
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccOk && !writes_to(Sm8750LlccWrsEn) &&
          writes_to(Sm8750LlccAlloc3) == 0,
          "unrelated skew is safe when the shared registers do not need writes");
    check_no_and_window();
    for (unsigned banks = 0; banks <= 15; banks++) {
        if (banks == Banks)
            continue;
        reset_model();
        g.banks = banks;
        CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccUnsupported && llcc.banks == banks &&
              llcc.trace.step == Sm8750LlccStepBanks && g.count == 2, "exact bank count gate");
        check_no_and_window();
    }

    for (unsigned slice = 9; slice <= 11; slice += 2) {
        for (unsigned a = 0; a < 4; a++) {
            reset_model();
            for (unsigned b = 0; b < Banks; b++)
                g.attr[b][slice][a] = 1;
            CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccPolicy && llcc.trace.slice == slice &&
                  llcc.trace.offset == offsets[a] + 64 * slice &&
                  llcc.pre.attr[(slice - 9) / 2][a].any == 1, "unapproved attribute");
            check_no_writes();
            check_no_and_window();
        }
    }
    reset_model();
    g.attr[0][11][2] = 0x1000;   /* single-bank non-matching ATTR visible in OR */
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccPolicy &&
          llcc.pre.attr[1][2].any == 0x1000 && llcc.pre.attr[1][2].valid == 1 && !llcc.pre.attr[1][2].all,
          "reject OR-visible single-bank ATTR mismatch");
    check_no_writes();
    check_no_and_window();

    /* (b) A firmware-skewed non-WRS ALGO word is programmed like Linux (update_bits to the sm8750_data target, all 0):
     * bits 9/11 are cleared, every other SCID bit is preserved, the slice activates, and the word's changed bit is set.
     * The pre value is kept so DisableGpu/rollback restores exactly the pre word. */
    for (unsigned i = 0; i < 8; i++) {
        const uint32_t offset = Sm8750LlccStaleEn + 8 * i;
        /* Hardware ALGO index -> shared[] index: STALE_EN..ALLOC2 are 3..9, ALLOC3 (i == 7) is 2. */
        const unsigned sh = i == 7 ? Sm8750LlccSharedAlloc3 : Sm8750LlccSharedStaleEn + i;
        reset_model();
        for (unsigned b = 0; b < Banks; b++) {
            g.algo[b][i] = 0xffffeffdu;                    /* firmware leaves GPU bits 9 and 11 set, SCID 12 clear */
            g.wrs[b][0] = gpu_bit;
            g.wrs_cacheable[b][0] = gpu_bit;
        }
        CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccOk && llcc.active == (1u << Sm8750LlccSliceGpu | 1u << Sm8750LlccSliceGpuHtw),
              "program GPU ALGO bits case %u", i);
        CHECK(writes_to(offset) == 1 && llcc.changed & (1u << (8 + sh)) &&
              llcc.pre.shared[sh].any == 0xffffeffdu, "ALGO case %u programmed and recorded", i);
        for (unsigned b = 0; b < Banks; b++)
            CHECK(g.algo[b][i] == 0xffffe5fdu, "ALGO case %u: only bits 9/11 replaced", i);
        check_no_and_window();
        Sm8750LlccCommitGpu(&llcc);
        Sm8750LlccDisableGpu(&io, &llcc);
    }
    reset_model();
    for (unsigned b = 0; b < Banks; b++) {
        g.state[b][9] = Sm8750LlccStatusActive;
        g.attr[b][9][1] = 0xffffffffu;
        g.attr[b][9][2] = 0x1100;
        g.attr[b][9][3] = 0x5800;
    }
    g.wrs[0][0] = island_bit;
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccPolicy && llcc.trace.offset == Sm8750LlccWrsEn,
          "reject active GPU slice missing WRS_EN bit");
    check_no_writes();
    check_no_and_window();
    reset_model();
    for (unsigned b = 0; b < Banks; b++) {
        g.state[b][9] = Sm8750LlccStatusActive;
        g.attr[b][9][1] = 0xffffffffu;
        g.attr[b][9][2] = 0x1100;
        g.attr[b][9][3] = 0x5800;
        g.wrs[b][0] = gpu_bit;
    }
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccPolicy && llcc.trace.offset == Sm8750LlccWrsCacheableEn,
          "reject active GPU slice missing WRS_CACHEABLE_EN bit");
    check_no_writes();
    check_no_and_window();
    reset_model();
    for (unsigned b = 0; b < Banks; b++)
        g.wrs[b][0] = 1u << 11;
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccPolicy, "reject unexpected SCID 11 WRS bit");
    check_no_writes();
    check_no_and_window();

    reset_model();
    g.state[0][9] = Sm8750LlccStatusActive;
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccPolicy && llcc.unknown == gpu_bit, "reject partial active slice");
    check_no_writes();
    check_no_and_window();
    reset_model();
    for (unsigned b = 0; b < Banks; b++)
        g.state[b][9] = Sm8750LlccStatusActive;
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccPolicy && llcc.active == gpu_bit && !llcc.owned,
          "reject active firmware slice with unprogrammed attributes");
    check_no_writes();
    check_no_and_window();

    reset_model();
    for (unsigned b = 0; b < Banks; b++) {
        g.wrs[b][0] = island_bit;
        g.wrs_cacheable[b][0] = island_bit;
        g.algo[b][7] = 1u << 30;
        g.attr[b][12][0] = 0x7fffffff;
        g.attr[b][11][2] = 0x1100;  /* a mixture of clean-slate and exact words on an inactive slice */
    }
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccOk && Sm8750LlccGpuScid(&llcc) == 9 &&
          llcc.active == (1u << Sm8750LlccSliceGpu | 1u << Sm8750LlccSliceGpuHtw) && llcc.owned == (1u << Sm8750LlccSliceGpu | 1u << Sm8750LlccSliceGpuHtw) && !llcc.unknown, "joint activation");
    check_no_and_window();
    check_or_only(&llcc.pre);
    check_or_only(&llcc.post);
    CHECK(llcc.pre.shared[Sm8750LlccSharedWrs].any == island_bit && llcc.pre.shared[Sm8750LlccSharedAlloc3].any == 1u << 30 &&
          llcc.post.shared[Sm8750LlccSharedWrs].any == (island_bit | gpu_bit) &&
          llcc.post.shared[Sm8750LlccSharedWrsCacheable].any == (island_bit | gpu_bit) &&
          llcc.post.shared[Sm8750LlccSharedAlloc3].any == 1u << 30, "survey and exact shared readback");
    CHECK(llcc.post.attr[0][3].any == 0x5800 && llcc.post.attr[1][3].any == 0x800 &&
          llcc.post.trp[0].any == Sm8750LlccStatusActive && llcc.post.trp[1].any == Sm8750LlccStatusActive, "post evidence");
    check_slice_attrs(9, 0, 0xffffffffu, 0x1100, 0x5800);
    check_slice_attrs(11, 0, 0xffffffffu, 0x1100, 0x0800);
    check_slice_attrs(12, 0x7fffffff, 0, 0, 0);
    CHECK(!writes_to(Sm8750LlccAlloc3) && !writes_to(offsets[2] + 64 * 11) && g.delays == 4, "owned words only");
    CHECK(first_index(Sm8750LlccBroadcastOr, offsets[3] + 64 * 11, 0) >= 0 &&
          first_index(Sm8750LlccBroadcastOr, Sm8750LlccAlloc2, 0) >= 0 &&
          first_index(Sm8750LlccBroadcastOr, Sm8750LlccAlloc2, 0) <
          first_index(Sm8750LlccBroadcastOr, offsets[1] + 64 * 9, 1), "full OR survey before any configuration");
    CHECK(first_index(Sm8750LlccBroadcastOr, ctrl9, 1) < first_index(Sm8750LlccBroadcastOr, ctrl11, 1), "pair order");
    check_attr_before_act();
    Sm8750LlccCommitGpu(&llcc);
    CHECK(Sm8750LlccDisableGpu(&io, &llcc) == Sm8750LlccOk, "quiesced release");
    check_no_and_window();
    check_inactive();
    check_slice_attrs(9, 0, 0xffffffffu, 0x1100, 0x5800);
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccOk && g.surveyed == 2 &&
          writes_to(ctrl9) == 6 && writes_to(ctrl11) == 6, "revalidate and reacquire on restart");
    check_no_and_window();
    Sm8750LlccCommitGpu(&llcc);

    /* (c) A firmware-skewed non-WRS ALGO word is restored exactly on rollback: AbortGpu writes the pre word back
     * verbatim (its GPU bits 9/11 and the unrelated SCID 12 bits included). After commit + DisableGpu the programmed
     * word stays, matching the WRS commit semantics. */
    reset_model();
    for (unsigned b = 0; b < Banks; b++) {
        g.algo[b][7] = 0xffffeffdu;
        g.algo[b][6] = 0xffffeffdu;
        g.wrs[b][0] = gpu_bit;
        g.wrs_cacheable[b][0] = gpu_bit;
    }
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccOk && llcc.active == (1u << Sm8750LlccSliceGpu | 1u << Sm8750LlccSliceGpuHtw) &&
          (llcc.changed & (1u << (8 + Sm8750LlccSharedAlloc3) | 1u << (8 + Sm8750LlccSharedAlloc2))) ==
          (1u << (8 + Sm8750LlccSharedAlloc3) | 1u << (8 + Sm8750LlccSharedAlloc2)),
          "skew programmed for ALLOC2 and ALLOC3");
    for (unsigned b = 0; b < Banks; b++)
        CHECK(g.algo[b][7] == 0xffffe5fdu && g.algo[b][6] == 0xffffe5fdu, "skew cleared in bits 9/11 only");
    Sm8750LlccAbortGpu(&io, &llcc);
    for (unsigned b = 0; b < Banks; b++)
        CHECK(g.algo[b][7] == 0xffffeffdu && g.algo[b][6] == 0xffffeffdu, "AbortGpu restored the exact pre words");
    CHECK(!llcc.changed && !llcc.owned, "changed cleared after restore");
    check_no_and_window();
    reset_model();
    for (unsigned b = 0; b < Banks; b++) {
        g.algo[b][7] = 0xffffeffdu;
        g.wrs[b][0] = gpu_bit;
        g.wrs_cacheable[b][0] = gpu_bit;
    }
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccOk && llcc.active == (1u << Sm8750LlccSliceGpu | 1u << Sm8750LlccSliceGpuHtw), "enable with skew");
    Sm8750LlccCommitGpu(&llcc);
    CHECK(Sm8750LlccDisableGpu(&io, &llcc) == Sm8750LlccOk, "quiesced release after commit");
    for (unsigned b = 0; b < Banks; b++)
        CHECK(g.algo[b][7] == 0xffffe5fdu, "commit then Disable keeps the programmed word");
    check_no_and_window();

    /* (d) The re-read guard is kept: a value that changes between the pre snapshot and the guarded write fails
     * Policy, with no ACT_CTRL issued and a full rollback. */
    reset_model();
    for (unsigned b = 0; b < Banks; b++) {
        g.algo[b][7] = 0xffffeffdu;
        g.wrs[b][0] = gpu_bit;
        g.wrs_cacheable[b][0] = gpu_bit;
    }
    g.rewrite_offset = Sm8750LlccAlloc3;
    g.rewrite_value = 0xfffffffd;   /* firmware sets SCID 12 after the survey saw the pre word */
    g.rewrite_skip = 1;             /* the survey is served the stored value; the guarded re-read sees the change */
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccPolicy && llcc.trace.step == Sm8750LlccStepShared &&
          llcc.trace.offset == Sm8750LlccAlloc3 && llcc.trace.value == 0xfffffffd &&
          llcc.trace.expect == 0xffffeffdu && !llcc.ready && !writes_to(ctrl9) && !writes_to(ctrl11),
          "concurrent change fails Policy before any trigger");
    CHECK(!llcc.owned && !llcc.changed, "no vote or configuration retained");
    check_no_and_window();

    /* (d2) The guard also fails closed when the guarded re-read itself fails: IoError, before any trigger. */
    reset_model();
    for (unsigned b = 0; b < Banks; b++) {
        g.algo[b][7] = 0xffffeffdu;
        g.wrs[b][0] = gpu_bit;
        g.wrs_cacheable[b][0] = gpu_bit;
    }
    g.fail_read_block = Sm8750LlccBroadcastOr;
    g.fail_read_offset = Sm8750LlccAlloc3;
    g.fail_read_skip = 1;   /* survey passes; refuse the guarded re-read of ALLOC3 */
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccIoError && llcc.trace.step == Sm8750LlccStepShared &&
          llcc.trace.offset == Sm8750LlccAlloc3 && !llcc.ready && !writes_to(ctrl9) && !writes_to(ctrl11),
          "guarded re-read IO failure fails closed before any trigger");
    CHECK(!llcc.owned && !llcc.changed, "no vote or configuration retained after guard IO failure");
    check_no_and_window();

    /* (e) A readback mismatch after a shared write still fails Readback, with rollback restoring the pre word. */
    reset_model();
    for (unsigned b = 0; b < Banks; b++) {
        g.algo[b][7] = 0xffffeffdu;
        g.wrs[b][0] = gpu_bit;
        g.wrs_cacheable[b][0] = gpu_bit;
    }
    g.ignore_offset = Sm8750LlccAlloc3;
    g.ignore_bank = Banks;   /* every bank drops the ALLOC3 write; the readback sees the pre value */
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccReadback && llcc.trace.step == Sm8750LlccStepShared &&
          llcc.trace.offset == Sm8750LlccAlloc3 && llcc.trace.value == 0xffffeffdu &&
          llcc.trace.expect == 0xffffe5fdu && !llcc.ready && !writes_to(ctrl9) && !writes_to(ctrl11),
          "readback mismatch fails Readback before any trigger");
    for (unsigned b = 0; b < Banks; b++)
        CHECK(g.algo[b][7] == 0xffffeffdu, "rollback restored the pre ALLOC3");
    check_no_and_window();

    reset_model();
    g.ignore_offset = offsets[3] + 64 * 11;
    g.ignore_bank = Banks;
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccReadback && llcc.trace.block == Sm8750LlccBroadcastOr &&
          llcc.trace.slice == 11 && !writes_to(ctrl9) && !writes_to(ctrl11), "ignored write detected before either trigger");
    check_slice_attrs(9, 0, 0, 0, 0);
    check_slice_attrs(11, 0, 0, 0, 0);
    CHECK(llcc.rollback_count == 1 && !llcc.changed, "configuration restored");
    check_no_and_window();

    for (unsigned fault = 0; fault < 3; fault++) {
        reset_model();
        for (unsigned b = 0; b < Banks; b++)
            g.wrs[b][0] = island_bit;
        if (fault == 0)
            g.timeout_slice = 11;
        else if (fault == 1)
            g.missing_active_slice = 11;   /* OR DEACTIVE clears but OR ACTIVE never sets */
        else
            g.fail_write_once = ctrl11 + Sm8750LlccActClearOffset;
        CHECK(Sm8750LlccEnableGpu(&io, &llcc) == (fault == 2 ? Sm8750LlccIoError : Sm8750LlccTimeout) &&
              llcc.trace.slice == 11, "SCID 11 fails after SCID 9 activates");
        if (fault == 1)
            CHECK(llcc.trace.step == Sm8750LlccStepState && llcc.trace.block == Sm8750LlccBroadcastOr &&
                  llcc.trace.expect == Sm8750LlccStatusActive, "positive OR ACTIVE test");
        CHECK(llcc.rollback_count == 1 && llcc.rollback_slices == (1u << Sm8750LlccSliceGpu | 1u << Sm8750LlccSliceGpuHtw) &&
              llcc.rollback_status[0] == Sm8750LlccOk && llcc.rollback_status[1] == Sm8750LlccOk &&
              writes_to(ctrl9) == 4 && writes_to(ctrl11) == 4 && !llcc.changed, "both attempted votes rolled back");
        check_inactive();
        check_slice_attrs(9, 0, 0, 0, 0);
        check_slice_attrs(11, 0, 0, 0, 0);
        for (unsigned b = 0; b < Banks; b++)
            CHECK(g.wrs[b][0] == island_bit && !g.wrs_cacheable[b][0], "restore only owned WRS bits");
        check_no_and_window();
    }

    reset_model();
    g.missing_active_slice = 9;
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccTimeout && llcc.trace.block == Sm8750LlccBroadcastOr &&
          !writes_to(ctrl11) && llcc.rollback_slices == gpu_bit, "stop on first slice failure");
    check_inactive();
    check_no_and_window();

    /* Fail-closed: a refused OR poll read ends as Sm8750LlccIoError with rollback and never leaves ready=1. */
    reset_model();
    for (unsigned b = 0; b < Banks; b++)
        g.wrs[b][0] = island_bit;
    g.fail_read_block = Sm8750LlccBroadcastOr;
    g.fail_read_offset = ctrl11 + Sm8750LlccStatusOffset;
    g.fail_read_skip = 1;    /* allow survey to pass; refuse the ACT_COMPLETE poll read */
    g.fail_read_count = 1;   /* allow rollback to complete and prove both votes rolled back */
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccIoError && llcc.trace.step == Sm8750LlccStepComplete &&
          llcc.trace.slice == 11 && llcc.trace.block == Sm8750LlccBroadcastOr &&
          llcc.trace.offset == ctrl11 + Sm8750LlccStatusOffset && !llcc.ready &&
          llcc.rollback_count == 1 && llcc.rollback_slices == (1u << Sm8750LlccSliceGpu | 1u << Sm8750LlccSliceGpuHtw) &&
          llcc.rollback_status[0] == Sm8750LlccOk && llcc.rollback_status[1] == Sm8750LlccOk &&
          writes_to(ctrl9) == 4 && writes_to(ctrl11) == 4 && !llcc.changed,
          "refused OR poll fails closed with full rollback");
    check_inactive();
    check_slice_attrs(9, 0, 0, 0, 0);
    check_slice_attrs(11, 0, 0, 0, 0);
    for (unsigned b = 0; b < Banks; b++)
        CHECK(g.wrs[b][0] == island_bit && !g.wrs_cacheable[b][0], "restore only owned WRS bits on poll IoError");
    check_no_and_window();

    /* Persistent refused OR poll read: rolls back slice 9, retains slice 11 unknown/owned, never ready, blocks retries. */
    reset_model();
    g.fail_read_block = Sm8750LlccBroadcastOr;
    g.fail_read_offset = ctrl11 + Sm8750LlccStatusOffset;
    g.fail_read_skip = 1;
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccIoError && !llcc.ready && Sm8750LlccGpuScid(&llcc) == -1 &&
          llcc.rollback_count == 1 && llcc.rollback_slices == (1u << Sm8750LlccSliceGpu | 1u << Sm8750LlccSliceGpuHtw) &&
          llcc.rollback_status[0] == Sm8750LlccOk && llcc.rollback_status[1] == Sm8750LlccIoError &&
          llcc.owned == (1u << 11) && llcc.unknown == (1u << 11),
          "persistent refused OR poll fails closed and keeps unresolved vote");
    check_no_and_window();
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccPolicy && !llcc.ready && llcc.rollback_count == 1,
          "unresolved poll IoError blocks retries");
    check_no_and_window();

    reset_model();
    g.timeout_slice = 11;
    g.stuck_deactivate_slice = 9;
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccTimeout && llcc.active == gpu_bit && llcc.owned == gpu_bit &&
          llcc.unknown == gpu_bit && llcc.rollback_status[0] == Sm8750LlccTimeout &&
          llcc.rollback_status[1] == Sm8750LlccOk && llcc.rollback.slice == 9 && llcc.changed &&
          Sm8750LlccGpuScid(&llcc) == -1, "failed rollback retains live/unknown vote and separate error");
    check_slice_attrs(9, 0, 0xffffffffu, 0x1100, 0x5800);
    check_no_and_window();
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccPolicy && llcc.rollback_count == 1, "unresolved transaction blocks retries");
    check_no_and_window();

    reset_model();
    for (unsigned b = 0; b < Banks; b++) {
        g.state[b][9] = Sm8750LlccStatusActive;
        g.attr[b][9][1] = 0xffffffffu;
        g.attr[b][9][2] = 0x1100;
        g.attr[b][9][3] = 0x5800;
        g.wrs[b][0] = g.wrs_cacheable[b][0] = gpu_bit;
    }
    g.timeout_slice = 11;
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccTimeout && llcc.active == gpu_bit && !llcc.owned &&
          llcc.rollback_slices == 1u << 11 && !writes_to(ctrl9) && Sm8750LlccGpuScid(&llcc) == -1,
          "never release a pre-existing vote on pair failure");
    check_no_and_window();
    g.timeout_slice = -1;
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccOk && Sm8750LlccGpuScid(&llcc) == 9, "reuse validated firmware vote");
    check_no_and_window();
    Sm8750LlccAbortGpu(&io, &llcc);  /* e.g. CP GBIF failure */
    CHECK(llcc.active == gpu_bit && !llcc.owned && !writes_to(ctrl9) && !llcc.changed, "abort preserves firmware vote");
    check_no_and_window();

    reset_model();
    g.fail_read_offset = offsets[2] + 64 * 11;
    g.fail_read_block = Sm8750LlccBroadcastOr;
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccIoError && llcc.trace.block == Sm8750LlccBroadcastOr &&
          llcc.pre.attr[1][2].valid == 0 && !llcc.ready, "failed preflight read");
    check_no_writes();
    check_no_and_window();
    CHECK(Sm8750LlccEnableGpu(NULL, &llcc) == Sm8750LlccArgument && Sm8750LlccEnableGpu(&io, NULL) == Sm8750LlccArgument,
          "invalid API arguments");
    test_cpuss();
    test_early_order();
    puts("PASS Sm8750Llcc: exact identity, SCT and ALGO/WRS policy, OR-only activation/polls/readback (zero AND accesses), "
         "GPU rollback and ownership, CPUSS PRE/POST, firmware path, bounded timeout, mismatch and WRS-only A/B");
    return 0;
}
