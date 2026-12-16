/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* PianoFastrpcPlan.c: the plan's pure functions; see PianoFastrpcPlan.h. */
#include "PianoFastrpcPlan.h"
#include <string.h>

const char *pf_stage_name(int stage) {
    static const char *const names[] = {
        "off", "waiting for the CDSP", "SMMU bypass", "buffer pool", "unsigned PD shell",
        "GLINK channel", "INIT_CREATE", "listener", "serving", "stopped",
    };
    if (stage < 0) stage = -stage;
    if (stage < 0 || stage > (int)(sizeof names / sizeof names[0]) - 1) return "?";
    return names[stage];
}

PfKnobs pf_knobs_default(void) {
    PfKnobs k = {1, 3, 0, 1, 1, 1};  /* enabled: piano-fastrpc defaults on (S47+); piano-fastrpc=0 turns it off */
    return k;
}

int pf_requested(const PfKnobs *k) {return k && k->enabled == 1;}

int pf_stage_allowed(const PfKnobs *k, int stage) {
    if (!pf_requested(k)) return 0;
    if (k->stop && (uint32_t)stage >= k->stop) return 0;
    return 1;  /* no per-stage skip rules yet: smmu=0 and selfpd=0 skip inside the stages, not ahead of them */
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
    return error == PF_SHELL_ENOENT && libdir && strcmp(libdir, PF_LIBDIR_STAGED) != 0;
}

int pf_shell_open_loop(PfOpenFn open, PfPauseFn pause, PfStopFn stop, void *ctx, unsigned waits, unsigned *opens) {
    unsigned calls = 1, pauses = 0;
    int rc = open(ctx);
    /* The loop's only exit with a result is OPEN's own answer: a wait spent, a final answer or a stop all return it. */
    while (pf_shell_retryable(rc) && pauses < waits && !stop(ctx)) {
        pause(ctx);
        ++pauses;
        if (stop(ctx)) break;
        ++calls;
        rc = open(ctx);
    }
    if (opens) *opens = calls;
    return rc;
}

int pf_park_request(int32_t *state) {
    if (*state != PF_PARK_PARKED) return 0;
    *state = PF_PARK_RETRY;
    return 1;
}
