/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* PianoFastrpcPlan.c: the plan's pure functions; see PianoFastrpcPlan.h. */
#include "PianoFastrpcPlan.h"
#include <string.h>

/* The disjoint CDSP compute-cb nodes of sm8750.dtsi (remoteproc@32300000/glink-edge/fastrpc), in DT order. */
static const PfComputeCb kComputeCbs[PF_CLIENTS] = {
    {1, 3, {{0x19c1, 0}, {0x0c21, 0}, {0x0c01, 0x40}}},
    {2, 4, {{0x1962, 0}, {0x0c02, 0x20}, {0x0c42, 0}, {0x19c2, 0}}},
    {3, 4, {{0x1963, 0}, {0x0c23, 0}, {0x0c03, 0x40}, {0x19c3, 0}}},
    {4, 4, {{0x1964, 0}, {0x0c24, 0}, {0x0c04, 0x40}, {0x19c4, 0}}},
    {5, 4, {{0x1965, 0}, {0x0c25, 0}, {0x0c05, 0x40}, {0x19c5, 0}}},
    {6, 4, {{0x1966, 0}, {0x0c06, 0x20}, {0x0c46, 0}, {0x19c6, 0}}},
    {7, 4, {{0x1967, 0}, {0x0c27, 0}, {0x0c07, 0x40}, {0x19c7, 0}}},
    {8, 4, {{0x1968, 0}, {0x0c08, 0x20}, {0x0c48, 0}, {0x19c8, 0}}},
    {12, 4, {{0x196c, 0}, {0x0c2c, 0x20}, {0x0c0c, 0x40}, {0x19cc, 0}}},
    {13, 5, {{0x196d, 0}, {0x0c0d, 0x20}, {0x0c2e, 0}, {0x0c4d, 0}, {0x19cd, 0}}},
};

const PfComputeCb *pf_compute_cb(unsigned index) {
    return index < PF_CLIENTS ? &kComputeCbs[index] : NULL;
}

unsigned pf_compute_cb_streams(const PfComputeCb *cb, uint16_t out[PF_CB_STREAMS]) {
    if (!cb || !out || cb->matches > PF_CB_MATCHES) return 0;
    unsigned count = 0;
    for (unsigned i = 0; i < cb->matches; ++i) {
        const uint32_t id = cb->match[i].id & 0x7fffu, mask = cb->match[i].mask & 0x7fffu;
        const uint32_t base = id & ~mask;
        /* Every combination of the ignored bits gives a stream ID the match covers. DT masks are single bits; the
         * general submask walk also covers a wider mask without a bound. */
        uint32_t sub = 0;
        for (;;) {
            const uint16_t sid = (uint16_t)(base | sub);
            int seen = 0;
            for (unsigned k = 0; k < count; ++k) seen |= out[k] == sid;
            if (!seen) {
                if (count >= PF_CB_STREAMS) return count;
                out[count++] = sid;
            }
            if (sub == mask) break;
            sub = (sub - mask) & mask;   /* next submask of mask in ascending order */
        }
    }
    return count;
}

const char *pf_stage_name(int stage) {
    static const char *const names[] = {
        "off", "waiting for the CDSP", "SMMU translation", "buffer pool", 0, "GLINK channel", 0, 0, "serving", "stopped",
    };
    if (stage < 0) stage = -stage;
    if (stage < 0 || stage > (int)(sizeof names / sizeof names[0]) - 1 || !names[stage]) return "?";
    return names[stage];
}

PfKnobs pf_knobs_default(void) {
    PfKnobs k = {1, 3, 0, 0};  /* enabled: piano-fastrpc defaults on (S47+); piano-fastrpc=0 turns it off */
    return k;
}

int pf_requested(const PfKnobs *k) {return k && k->enabled == 1;}

int pf_stage_allowed(const PfKnobs *k, int stage) {
    if (!pf_requested(k)) return 0;
    return !k->stop || (uint32_t)stage < k->stop;
}

uint64_t pf_init_mem_bytes(uint64_t filelen) {
    const uint64_t want = filelen * 4 > PF_INIT_FILELEN_MAX ? filelen * 4 : PF_INIT_FILELEN_MAX;
    return (want + 0xfffffull) & ~0xfffffull;
}

int pf_init_create_plan(const PfInitCreate *in, uint32_t *sc, uint64_t pages_addr[1], uint64_t pages_size[1],
                        uint8_t inbuf[24], uint32_t *rmid) {
    if (!in || !sc || !pages_addr || !pages_size || !inbuf || !rmid) return -1;
    if (!in->imem_dsp || !in->imem_len) return -2;
    if (!in->name || !in->name[0] || strlen(in->name) >= PF_INIT_NAME_MAX) return -3;
    if (!in->file_dsp || !in->file_len || in->file_len > PF_INIT_FILELEN_MAX) return -4;
    const uint32_t namelen = (uint32_t)strlen(in->name) + 1;
    memset(inbuf, 0, 24);
    inbuf[0] = (uint8_t)in->client_id;         /* int client_id */
    inbuf[4] = (uint8_t)(namelen & 0xff);      /* u32 namelen */
    inbuf[5] = (uint8_t)(namelen >> 8);
    inbuf[8] = (uint8_t)(in->file_len & 0xff); /* u32 filelen */
    inbuf[9] = (uint8_t)((in->file_len >> 8) & 0xff);
    inbuf[10] = (uint8_t)((in->file_len >> 16) & 0xff);
    inbuf[11] = (uint8_t)((in->file_len >> 24) & 0xff);
    inbuf[12] = 1;                             /* u32 pageslen = 1 */
    inbuf[16] = (uint8_t)(in->attrs & 0xff);   /* u32 attrs */
    inbuf[17] = (uint8_t)((in->attrs >> 8) & 0xff);
    inbuf[20] = (uint8_t)(in->siglen & 0xff);  /* u32 siglen */
    inbuf[21] = (uint8_t)((in->siglen >> 8) & 0xff);
    pages_addr[0] = in->imem_dsp;
    pages_size[0] = in->imem_len;
    *rmid = in->attrs ? PF_RMID_INIT_CREATE_ATTR : PF_RMID_INIT_CREATE;
    *sc = pf_sc(*rmid, 4, 0);
    return 0;
}

int pf_libdir_fallback(int error, const char *libdir) {
    /* A missing file of another library directory is tried in the staged copy. The staged copy itself is not tried
     * twice, and any other answer (an unreadable or empty file, a name that does not fit) stays final. */
    return error == PF_FILE_ENOENT && libdir && strcmp(libdir, PF_LIBDIR_STAGED) != 0;
}

unsigned pf_libdir_search(const char *libdir, const char *out[3]) {
    const char *const candidates[3] = {
        (libdir && libdir[0]) ? libdir : PF_LIBDIR_DEFAULT,
        PF_LIBDIR_STAGED,
        PF_LIBDIR_APPS,
    };
    unsigned count = 0;
    if (!out) return 0;
    for (unsigned i = 0; i < 3u; ++i) {
        int dup = 0;
        for (unsigned k = 0; k < count; ++k) dup |= strcmp(out[k], candidates[i]) == 0;
        if (!dup) out[count++] = candidates[i];
    }
    return count;
}
