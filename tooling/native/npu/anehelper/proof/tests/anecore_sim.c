// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host simulator for the helper's request handling: a fake transport (caller memory as named ranges, surfaces as
// exact-size heap blocks so that the sanitizers see any byte written outside them) replays the call sequence measured
// on a Mac: create on the regular path, open and request on the direct path.
// usage: anecore_sim DAEMON_ROOT STORE_ROOT CACHE_ID OUTDIR CASE [input.f32 ...]
// CASE: ok | subset | short-surface | bad-handle | dup-symbol | sym-range | no-id | copyin-fail | destroy | repeat |
//       populate-short | prepare-bad-handle | copyout-fail | map-fail
// copyout-fail / map-fail: the transport refuses the call (what a detaching control connection or a request cancelled
// under a map looks like to the helper): the program is not kept, nothing is written, every earlier map is released.
// After create the simulator does what the client library does on the regular path (read in the 27.3 library): it
// sizes and attaches the description buffer, calls populate, derives its pointers, then prepares.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../aneabi.h"
#include "../anecore.h"
#include "../anegraph.h"

enum { kArgsAddr = 0x100000000ull, kOutAddr = 0x200000000ull, kBufAddr = 0x300000000ull, kMaxSurf = 64 };

typedef struct {
    uint8_t args[kAneCreateArgsBytes], out[kAneCreateOutBytes];
    int fail_copy_in, fail_copy_out, fail_map_after;   // fail_map_after: maps that succeed before one is refused (-1: never)
    int maps_done;
    uint8_t *buf;                    // the description buffer, an exact-size heap block
    uint64_t buf_len;
    int out_read;                    // the current call has read the create output (the transport's rule: a range
                                     // may be written only when the bytes the helper was given or has read name it)
    struct { uint32_t id; uint8_t *bytes; uint64_t len; int mapped; } surf[kMaxSurf];
    int n_surf;
    uint32_t status;
    uint8_t reply[0x100];
    uint32_t reply_len;
    int completes;
    int async_sent;
    uint64_t async_callback, async_refcon, async_args[16];
} Sim;

static int sim_complete(void *ctx, uint64_t request, uint32_t status, const void *out, uint32_t len)
{
    Sim *s = ctx;
    (void)request;
    s->completes++; s->status = status; s->reply_len = len;
    if (len > sizeof s->reply) return -1;
    if (len) memcpy(s->reply, out, len);
    return 0;
}

static int sim_complete_async(void *ctx, uint64_t request, uint64_t callback, uint64_t refcon, const uint64_t *args, uint32_t nargs)
{
    Sim *s = ctx;
    (void)request;
    if (nargs > 16) return -1;
    s->completes++; s->status = 0; s->reply_len = 0; s->async_sent++;
    s->async_callback = callback; s->async_refcon = refcon;
    memcpy(s->async_args, args, nargs * sizeof *args);
    return 0;
}

static int sim_copy_in(void *ctx, uint64_t request, uint64_t address, void *buf, uint32_t len)
{
    Sim *s = ctx;
    (void)request;
    if (s->fail_copy_in) return -1;
    if (address == kOutAddr && len <= sizeof s->out) { memcpy(buf, s->out, len); s->out_read = 1; return 0; }
    if (address != kArgsAddr || len > sizeof s->args) return -1;
    memcpy(buf, s->args, len);
    return 0;
}

static int sim_copy_out(void *ctx, uint64_t request, uint64_t address, const void *buf, uint32_t len)
{
    Sim *s = ctx;
    (void)request;
    if (s->fail_copy_out) return -1;
    if (address == kBufAddr && s->out_read && s->buf && len <= s->buf_len) { memcpy(s->buf, buf, len); return 0; }
    if (address != kOutAddr || len > sizeof s->out) return -1;
    memcpy(s->out, buf, len);
    return 0;
}

static int sim_map(void *ctx, uint64_t request, uint32_t id, int writable, AHSurface *out)
{
    Sim *s = ctx;
    (void)request; (void)writable;
    if (s->fail_map_after >= 0 && s->maps_done++ >= s->fail_map_after) return -1;
    for (int i = 0; i < s->n_surf; i++) if (s->surf[i].id == id) {
        s->surf[i].mapped++;
        *out = (AHSurface){s->surf[i].bytes, s->surf[i].len, (uint64_t)i + 1, 0};
        return 0;
    }
    return -1;
}

static int sim_unmap(void *ctx, uint64_t token)
{
    Sim *s = ctx;
    if (token < 1 || token > (uint64_t)s->n_surf) return -1;
    s->surf[token - 1].mapped--;
    return 0;
}

static int by_name(const void *a, const void *b) { return strcmp(*(const char *const *)a, *(const char *const *)b); }

// Symbol index of a port: its rank among the names in byte order (what the daemon reports).
static int rank_of(const AGGraph *g, int outputs, int port)
{
    const int n = outputs ? ag_output_count(g) : ag_input_count(g);
    const char *names[kMaxSurf];
    for (int i = 0; i < n; i++) names[i] = (outputs ? ag_output(g, i) : ag_input(g, i)).name;
    const char *mine = names[port];
    qsort(names, (size_t)n, sizeof names[0], by_name);
    for (int i = 0; i < n; i++) if (names[i] == mine) return i;
    return -1;
}

static uint64_t at(AGPort p, int c, int y, int x)
{
    return (uint64_t)(c / p.interleave) * p.plane_stride + (uint64_t)y * p.row_stride + ((uint64_t)x * p.interleave + (uint64_t)(c % p.interleave)) * p.elem_bytes;
}
static uint64_t span(AGPort p) { return at(p, p.c - 1, p.h - 1, p.w - 1) + p.elem_bytes; }

int main(int argc, char **argv)
{
    if (argc < 6) { fprintf(stderr, "usage: anecore_sim DAEMON_ROOT STORE_ROOT CACHE_ID OUTDIR CASE [input.f32 ...]\n"); return 2; }
    const char *cache_id = argv[3], *outdir = argv[4], *kase = argv[5];
    Sim *s = calloc(1, sizeof *s);
    const AHTransport t = {s, sim_complete, sim_copy_in, sim_copy_out, sim_map, sim_unmap, sim_complete_async};
    const ASConfig cfg = {.daemon_root = {"/nonexistent-root", argv[1]}, .n_roots = 2, .store_root = argv[2]};
    AHCore *core = ah_create(&t, &cfg, stdout);
    if (getenv("ANECORE_SIM_TRACE")) ah_set_trace(core, getenv("ANECORE_SIM_TRACE"), 2);
    uint8_t dir[kAneDirBytes] = {0}, open_in[kAneOpenBytes] = {0}, *req = calloc(1, kAneReqBytes);
    const uint64_t a = kArgsAddr, al = sizeof s->args, o = kOutAddr, ol = sizeof s->out;
    memcpy(dir + kAneDirArgsAddr, &a, 8); memcpy(dir + kAneDirArgsLen, &al, 8); memcpy(dir + kAneDirOutAddr, &o, 8); memcpy(dir + kAneDirOutLen, &ol, 8);
    if (!strcmp(kase, "id-in-path")) {      // a load from the daemon's cache: no identifier text, the program path names both folders
        char path[300];
        snprintf(path, sizeof path, "/cache/27X1/ModelAssetsCache/client/%.64s/%.64s/model.hwx", cache_id, cache_id + 65);
        memcpy(s->args + kAneCreateArgsModelPath, path, strlen(path));
    } else if (strcmp(kase, "no-id")) memcpy(s->args + kAneCreateArgsCacheId, cache_id, strlen(cache_id));
    s->fail_copy_in = !strcmp(kase, "copyin-fail");
    s->fail_copy_out = !strcmp(kase, "copyout-fail");
    s->fail_map_after = !strcmp(kase, "map-fail") ? 1 : -1;

    AHRequest r = {.request_id = 1, .client_id = 1, .pid = 100, .process = "aned", .path = kAnePathRegular, .selector = kAneRegCreate,
                   .struct_in = sizeof dir, .inl = dir};
    ah_handle(core, &r);
    uint64_t handle; uint32_t nin, nout;
    memcpy(&handle, s->out + kAneCreateOutHandle, 8); memcpy(&nin, s->out + kAneCreateOutInputs, 4); memcpy(&nout, s->out + kAneCreateOutOutputs, 4);
    printf("create status=0x%x handle=%s inputs=%u outputs=%u completes=%d\n", s->status, handle ? "set" : "0", nin, nout, s->completes);
    if (s->status) { ah_write_routes(core, stdout); ah_destroy(core); free(req); free(s); return 0; }

    // The simulator learns the tensor layout the way a client does from the daemon: here straight from the stored graph.
    char gdir[1600], err[200];
    snprintf(gdir, sizeof gdir, "%s/%s", argv[2], cache_id);
    AGGraph *g = ag_load(gdir, err, sizeof err);
    if (!g) { fprintf(stderr, "sim: %s\n", err); return 1; }

    // The daemon's own open of the device, then the status read the library makes when the reply says "regular".
    uint8_t reg_open[kAneOpenBytes] = {0};
    memset(reg_open + 0x18, 0xff, 4);
    AHRequest ro = {.request_id = 10, .client_id = 1, .pid = 100, .process = "aned", .path = kAnePathRegular, .selector = kAneRegOpen,
                    .struct_in = sizeof reg_open, .struct_out = kAneOpenBytes, .inl = reg_open};
    ah_handle(core, &ro);
    printf("regular open status=0x%x state=%u\n", s->status, s->reply[kAneOpenReplyRegularState]);
    AHRequest st = {.request_id = 11, .client_id = 1, .pid = 100, .process = "aned", .path = kAnePathRegular, .selector = kAneRegStatus, .struct_out = kAneStatusBytes};
    ah_handle(core, &st);
    printf("status status=0x%x reply=%u\n", s->status, s->reply_len);

    // Populate: the library's size rule and pointer setup.
    uint32_t nproc;
    memcpy(&nproc, s->out + kAneCreateOutProcedures, 4);
    const uint64_t need = (uint64_t)(nin + nout) * kAneTensorBytes + (uint64_t)nproc * kAneProcBytes;
    s->buf_len = !strcmp(kase, "populate-short") ? need - 1 : need;
    s->buf = calloc(1, (size_t)s->buf_len);
    const uint64_t ba = kBufAddr;
    memcpy(s->out + kAneCreateOutBuffer, &ba, 8); memcpy(s->out + kAneCreateOutBufferBytes, &s->buf_len, 8);
    s->out_read = 0;
    AHRequest po = {.request_id = 12, .client_id = 1, .pid = 100, .process = "aned", .path = kAnePathRegular, .selector = kAneRegPopulate,
                    .struct_in = sizeof dir, .inl = dir};
    ah_handle(core, &po);
    printf("populate status=0x%x procedures=%u bytes=%llu\n", s->status, nproc, (unsigned long long)need);
    if (!s->status) {
        const uint8_t *in_names = s->buf + (size_t)nin * kAneTensorNames, *outs = s->buf + (size_t)nin * kAneTensorBytes;
        const uint8_t *out_names = outs + (size_t)nout * kAneTensorNames, *proc = outs + (size_t)nout * kAneTensorBytes;
        uint32_t size, id, ci, co, idx;
        for (uint32_t i = 0; i < nin; i++) { memcpy(&size, s->buf + 4 * i, 4); printf("described input %u name=%s bytes=%u\n", i, (const char *)in_names + (size_t)i * kAneNameBytes, size); }
        for (uint32_t i = 0; i < nout; i++) { memcpy(&size, outs + 4 * i, 4); printf("described output %u name=%s bytes=%u\n", i, (const char *)out_names + (size_t)i * kAneNameBytes, size); }
        memcpy(&id, proc + kAneProcId, 4); memcpy(&ci, proc + kAneProcInputCount, 4); memcpy(&co, proc + kAneProcOutputCount, 4);
        memcpy(&idx, proc + kAneProcOutputs + 4 * (co ? co - 1 : 0), 4);
        printf("described procedure name=%s id=%u inputs=%u outputs=%u last_output_index=%u\n", (const char *)proc, id, ci, co, idx);
    }
    uint8_t prep[kAnePrepareBytes] = {0};
    const uint64_t prep_handle = !strcmp(kase, "prepare-bad-handle") ? handle + 55 : handle;
    memcpy(prep + kAnePrepareHandle, &prep_handle, 8);
    memset(prep + kAnePrepareReplyBuffer, 0xee, 8);
    AHRequest pr = {.request_id = 13, .client_id = 1, .pid = 100, .process = "aned", .path = kAnePathRegular, .selector = kAneRegPrepare,
                    .struct_in = sizeof prep, .struct_out = sizeof prep, .inl = prep};
    ah_handle(core, &pr);
    uint64_t inter = 1;
    if (s->reply_len == sizeof prep) memcpy(&inter, s->reply + kAnePrepareReplyBuffer, 8);
    printf("prepare status=0x%x reply=%u buffer_handle=%llu\n", s->status, s->reply_len, (unsigned long long)inter);

    if (!strcmp(kase, "destroy")) {
        AHRequest d = {.request_id = 5, .client_id = 1, .pid = 100, .process = "aned", .path = kAnePathRegular, .selector = kAneRegDestroy, .struct_in = 0x10, .inl = s->out};
        ah_handle(core, &d);
        printf("destroy status=0x%x\n", s->status);
    }
    const uint64_t open_handle = !strcmp(kase, "bad-handle") ? handle + 77 : handle;
    memcpy(open_in + kAneOpenHandle, &open_handle, 8);
    open_in[kAneOpenReplyRegularState] = 7;           // whatever the application sent there, the reply says 0
    const uint64_t cb_fn = 0x1b2587554ull, cb_ref = 0x600001234560ull;
    if (strcmp(kase, "no-wait-no-target")) { memcpy(open_in + kAneOpenCallback, &cb_fn, 8); memcpy(open_in + kAneOpenRefcon, &cb_ref, 8); }
    const int no_wait = !strncmp(kase, "no-wait", 7);
    AHRequest op = {.request_id = 2, .client_id = 2, .pid = 200, .process = "app", .path = kAnePathDirect, .selector = kAneDirOpen,
                    .struct_in = sizeof open_in, .struct_out = kAneOpenBytes, .inl = open_in};
    ah_handle(core, &op);
    printf("open status=0x%x reply=%u\n", s->status, s->reply_len);
    if (s->reply_len == kAneOpenBytes) printf("direct open state=%u\n", s->reply[kAneOpenReplyRegularState]);

    const int gi = ag_input_count(g), go = ag_output_count(g), req_out = !strcmp(kase, "subset") ? 1 : go;
    uint32_t k = 0, v;
    memcpy(req + kAneReqHandle, &open_handle, 8);
    v = (uint32_t)gi; memcpy(req + kAneReqInputCount, &v, 4);
    v = (uint32_t)req_out; memcpy(req + kAneReqOutputCount, &v, 4);
    int out_surface[kMaxSurf];
    for (int side = 0; side < 2; side++) for (int port = 0; port < (side ? req_out : gi); port++, k++) {
        const AGPort p = side ? ag_output(g, port) : ag_input(g, port);
        uint64_t len = span(p);
        if (!strcmp(kase, "short-surface") && side && port == req_out - 1) len -= 1;
        const int si = s->n_surf++;
        s->surf[si].id = 0x190 + (uint32_t)si; s->surf[si].len = len; s->surf[si].bytes = malloc(len);
        memset(s->surf[si].bytes, 0xee, len);
        if (side) out_surface[port] = si;
        if (!side) {
            float *in = calloc((size_t)p.c * p.h * p.w, sizeof(float));
            FILE *f = 6 + port < argc ? fopen(argv[6 + port], "rb") : NULL;
            // An input that was named has to be there in full: a silent zero input would make every later comparison void.
            if (6 + port < argc && (!f || fread(in, sizeof(float), (size_t)p.c * p.h * p.w, f) != (size_t)p.c * p.h * p.w)) {
                fprintf(stderr, "sim: input %d (%s) missing or short\n", port, argv[6 + port]);
                return 1;
            }
            if (f) fclose(f);
            for (int c = 0; c < p.c; c++) for (int y = 0; y < p.h; y++) for (int x = 0; x < p.w; x++) {
                const float fv = in[((size_t)c * p.h + y) * p.w + x];
                const _Float16 h = (_Float16)fv;
                if (p.elem_bytes == 1) s->surf[si].bytes[at(p, c, y, x)] = (uint8_t)fv;
                else memcpy(s->surf[si].bytes + at(p, c, y, x), &h, 2);
            }
            free(in);
        }
        uint32_t sym = (uint32_t)rank_of(g, side, port);
        if (!strcmp(kase, "dup-symbol") && side && port == 1) sym = (uint32_t)rank_of(g, 1, 0);
        if (!strcmp(kase, "sym-range") && side && port == 0) sym = 4000;
        memcpy(req + kAneReqSurfaceIds + 4 * k, &s->surf[si].id, 4);
        memcpy(req + kAneReqSymbolIndices + 4 * k, &sym, 4);
    }
    const int rounds = !strcmp(kase, "repeat") ? 3 : 1;
    for (int round = 0; round < rounds; round++) {
        const uint64_t txn = (uint64_t)round;
        memcpy(req + kAneReqTransaction, &txn, 8);
        const int before = s->completes;
        AHRequest rq = {.request_id = 10 + (uint64_t)round, .client_id = 2, .pid = 200, .process = "app", .path = kAnePathDirect, .selector = kAneDirRequest,
                        .scalar_in_count = 1, .scalar_in = {no_wait ? 0 : 1}, .struct_in = kAneReqBytes, .struct_out = kAneReqReplyBytes, .inl = req};
        ah_handle(core, &rq);
        uint64_t echo_txn = ~0ull, echo_handle = 0;
        if (s->reply_len >= 0x10) { memcpy(&echo_txn, s->reply, 8); memcpy(&echo_handle, s->reply + 8, 8); }
        uint32_t state = 0;
        if (s->reply_len >= 0x40) memcpy(&state, s->reply + kAneReqReplyState, 4);
        if (no_wait) {
            const uint64_t *a = s->async_args;
            printf("request status=0x%x reply=%u completes=%d message=%d target=%d transaction=%d handle=%d state=%llu event=%llu\n", s->status, s->reply_len,
                   s->completes - before, s->async_sent, s->async_callback == cb_fn && s->async_refcon == cb_ref,
                   (a[kAneAsyncTransactionLow] | a[kAneAsyncTransactionHigh] << 32) == txn, (a[kAneAsyncHandleLow] | a[kAneAsyncHandleHigh] << 32) == open_handle,
                   (unsigned long long)a[kAneAsyncState], (unsigned long long)a[kAneAsyncEvent]);
        } else
        printf("request status=0x%x reply=%u completes=%d echo=%d state=%u\n", s->status, s->reply_len, s->completes - before, echo_txn == txn && echo_handle == open_handle, state);
    }
    int still_mapped = 0, untouched = 0;
    for (int i = 0; i < s->n_surf; i++) still_mapped += s->surf[i].mapped;
    for (int port = 0; port < req_out; port++) {
        const AGPort p = ag_output(g, port);
        const int si = out_surface[port];
        int clean = 1;
        for (uint64_t i = 0; i < s->surf[si].len; i++) if (s->surf[si].bytes[i] != 0xee) { clean = 0; break; }
        untouched += clean;
        if (s->status) continue;
        char path[1700];
        snprintf(path, sizeof path, "%s/%d.f32", outdir, port);
        FILE *f = fopen(path, "wb");
        for (int c = 0; f && c < p.c; c++) for (int y = 0; y < p.h; y++) for (int x = 0; x < p.w; x++) {
            _Float16 h; memcpy(&h, s->surf[si].bytes + at(p, c, y, x), 2);
            const float fv = (float)h; fwrite(&fv, 4, 1, f);
        }
        if (f) fclose(f);
    }
    printf("surfaces still_mapped=%d outputs_untouched=%d of %d\n", still_mapped, untouched, req_out);
    ah_write_routes(core, stdout);
    for (int i = 0; i < s->n_surf; i++) free(s->surf[i].bytes);
    ag_free(g); ah_destroy(core); free(req); free(s->buf); free(s);
    return 0;
}
