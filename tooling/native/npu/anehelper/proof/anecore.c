// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "anecore.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "aneabi.h"
#include "anegraph.h"

enum { kMaxPrograms = 256, kMaxRoutes = 512, kMaxClients = 64 };

typedef struct {
    uint64_t handle;                 // 0 = free slot
    AGGraph *graph;
    int n_in, n_out;
    int *in_port, *out_port;         // symbol index -> graph port (names in byte order, as the daemon reports them)
    int route;
} Program;

typedef struct {
    char cache_id[130];
    char source[256];
    char reason[160];                // empty = served from the input graph
    unsigned creates, requests, failed_requests;
    double last_ms;
} Route;

struct AHCore {
    AHTransport t;
    ASConfig store;
    FILE *log;
    Program prog[kMaxPrograms];
    Route route[kMaxRoutes];
    int n_routes;
    uint64_t next_handle;
    char trace_dir[512];
    unsigned trace_left, trace_seq;
    int tracing;                     // the call being handled is traced
    struct { uint64_t id, callback, refcon; } client[kMaxClients];   // an application's completion target, from its open
};

void ah_set_trace(AHCore *c, const char *dir, unsigned max_calls)
{
    snprintf(c->trace_dir, sizeof c->trace_dir, "%s", dir ? dir : "");
    c->trace_left = dir ? max_calls : 0;
}

static void trace_blob(AHCore *c, const AHRequest *r, const char *what, const void *bytes, size_t len)
{
    char path[700];
    if (!c->tracing || !len) return;
    snprintf(path, sizeof path, "%s/%04u-p%u-s%u-%s.bin", c->trace_dir, c->trace_seq, r->path, r->selector, what);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fwrite(bytes, 1, len, f);
    fclose(f);
}

static void say(AHCore *c, const char *fmt, ...)
{
    if (!c->log) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(c->log, fmt, ap);
    va_end(ap);
    fputc('\n', c->log);
    fflush(c->log);
}

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static void wr32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void wr64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static double now_ms(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec * 1e3 + ts.tv_nsec * 1e-6; }

AHCore *ah_create(const AHTransport *t, const ASConfig *store, FILE *log)
{
    AHCore *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->t = *t; c->store = *store; c->log = log;
    c->next_handle = 0x00a10001;
    return c;
}

static void drop_program(Program *p)
{
    ag_free(p->graph); free(p->in_port); free(p->out_port);
    memset(p, 0, sizeof *p);
}

void ah_destroy(AHCore *c)
{
    if (!c) return;
    for (int i = 0; i < kMaxPrograms; i++) if (c->prog[i].handle) drop_program(&c->prog[i]);
    free(c);
}

// Programs belong to the daemon's create / destroy; a closing application only takes its completion target with it.
void ah_client_closed(AHCore *c, uint64_t client_id)
{
    for (int i = 0; i < kMaxClients; i++) if (c->client[i].id == client_id) memset(&c->client[i], 0, sizeof c->client[i]);
}

static void remember_client(AHCore *c, const AHRequest *r)
{
    int at = -1;
    for (int i = 0; i < kMaxClients; i++) {
        if (c->client[i].id == r->client_id) { at = i; break; }
        if (at < 0 && !c->client[i].id) at = i;
    }
    if (at < 0 || !r->client_id || r->struct_in < kAneOpenRefcon + 8) return;     // table full: its no-wait requests are refused
    c->client[at].id = r->client_id;
    c->client[at].callback = rd64(r->inl + kAneOpenCallback);
    c->client[at].refcon = rd64(r->inl + kAneOpenRefcon);
}

static Program *find_program(AHCore *c, uint64_t handle)
{
    for (int i = 0; handle && i < kMaxPrograms; i++) if (c->prog[i].handle == handle) return &c->prog[i];
    return NULL;
}

static int route_for(AHCore *c, const char *cache_id)
{
    for (int i = 0; i < c->n_routes; i++) if (!strcmp(c->route[i].cache_id, cache_id)) return i;
    const int i = c->n_routes < kMaxRoutes ? c->n_routes++ : kMaxRoutes - 1;   // the last row is reused when the table is full
    memset(&c->route[i], 0, sizeof c->route[i]);
    snprintf(c->route[i].cache_id, sizeof c->route[i].cache_id, "%s", cache_id);
    return i;
}

void ah_write_routes(const AHCore *c, FILE *out)
{
    for (int i = 0; i < c->n_routes; i++) {
        const Route *r = &c->route[i];
        fprintf(out, "route=%s creates=%u requests=%u failed=%u last_ms=%.2f id=%.16s source=%s%s%s\n", r->reason[0] ? "refused" : "input-graph",
                r->creates, r->requests, r->failed_requests, r->last_ms, r->cache_id, r->source, r->reason[0] ? " reason=" : "", r->reason);
    }
}

// Symbol order: names in byte order (measured on two models: "add_20" before "add_4").
typedef struct { const char *name; int port; } Sym;
static int sym_cmp(const void *a, const void *b) { return strcmp(((const Sym *)a)->name, ((const Sym *)b)->name); }

static int *symbol_order(const AGGraph *g, int outputs, int n)
{
    Sym *s = calloc((size_t)n + 1, sizeof *s);
    int *order = calloc((size_t)n + 1, sizeof *order);
    for (int i = 0; s && order && i < n; i++) { s[i].name = (outputs ? ag_output(g, i) : ag_input(g, i)).name; s[i].port = i; }
    if (s && order) { qsort(s, (size_t)n, sizeof *s, sym_cmp); for (int i = 0; i < n; i++) order[i] = s[i].port; }
    else { free(order); order = NULL; }
    free(s);
    return order;
}

// Where element [c, y, x] of a tensor sits in its surface: planes of rows; a row holds `interleave` channels side by
// side per position (1 for float16 tensors, the channel count for a pixel buffer).
static uint64_t elem_at(AGPort p, int c, int y, int x)
{
    return (uint64_t)(c / p.interleave) * (uint64_t)p.plane_stride + (uint64_t)y * (uint64_t)p.row_stride +
           ((uint64_t)x * p.interleave + (uint64_t)(c % p.interleave)) * p.elem_bytes;
}

// The bytes a tensor needs in its surface, or 0 when the stated strides cannot hold it.
static uint64_t tensor_span(AGPort p)
{
    if (p.interleave < 1 || p.c % p.interleave || p.row_stride < (long long)p.w * p.interleave * p.elem_bytes || p.plane_stride < p.row_stride * p.h) return 0;
    return elem_at(p, p.c - 1, p.h - 1, p.w - 1) + p.elem_bytes;
}

static void create(AHCore *c, const AHRequest *r)
{
    uint8_t *args = NULL, out[kAneCreateOutBytes];
    char cache_id[130] = "", dir[1700], reason[160] = "", err[200] = "";
    uint32_t status = kAneUnsupported;
    int ri = -1;
    Program *p = NULL;
    if (r->struct_in < kAneDirBytes) { snprintf(reason, sizeof reason, "create without a directory"); goto done; }
    const uint64_t args_addr = rd64(r->inl + kAneDirArgsAddr), args_len = rd64(r->inl + kAneDirArgsLen);
    const uint64_t out_addr = rd64(r->inl + kAneDirOutAddr), out_len = rd64(r->inl + kAneDirOutLen);
    if (args_len < 0x10 || args_len > (1u << 16) || out_len < kAneCreateOutBytes) { snprintf(reason, sizeof reason, "create directory sizes %llu / %llu", (unsigned long long)args_len, (unsigned long long)out_len); goto done; }
    args = malloc((size_t)args_len);
    if (!args || c->t.copy_in(c->t.ctx, r->request_id, args_addr, args, (uint32_t)args_len)) { snprintf(reason, sizeof reason, "cannot read the create arguments"); goto done; }
    trace_blob(c, r, "args", args, (size_t)args_len);
    if (!as_find_cache_id(args, (size_t)args_len, cache_id)) { snprintf(reason, sizeof reason, "no cache identifier in the create arguments"); goto done; }
    ri = route_for(c, cache_id);
    c->route[ri].creates++;
    if (as_resolve(&c->store, cache_id, dir, sizeof dir, c->route[ri].source, sizeof c->route[ri].source, reason, sizeof reason)) goto done;
    for (int i = 0; i < kMaxPrograms && !p; i++) if (!c->prog[i].handle) p = &c->prog[i];
    if (!p) { snprintf(reason, sizeof reason, "program table full"); status = kAneNoMemory; goto done; }
    p->graph = ag_load_with(dir, as_open_weights, NULL, err, sizeof err);
    if (!p->graph) { snprintf(reason, sizeof reason, "graph: %.140s", err); p = NULL; goto done; }
    p->n_in = ag_input_count(p->graph); p->n_out = ag_output_count(p->graph);
    p->in_port = symbol_order(p->graph, 0, p->n_in); p->out_port = symbol_order(p->graph, 1, p->n_out);
    int ok = p->in_port && p->out_port && p->n_in + p->n_out <= kAneReqMaxSurfaces;
    for (int i = 0; ok && i < p->n_in; i++) ok = tensor_span(ag_input(p->graph, i)) != 0;
    for (int i = 0; ok && i < p->n_out; i++) ok = tensor_span(ag_output(p->graph, i)) != 0;
    if (!ok) { snprintf(reason, sizeof reason, "graph states no usable surface strides"); drop_program(p); p = NULL; goto done; }
    memset(out, 0, sizeof out);
    wr64(out + kAneCreateOutHandle, c->next_handle);
    wr32(out + kAneCreateOutInputs, (uint32_t)p->n_in);
    wr32(out + kAneCreateOutOutputs, (uint32_t)p->n_out);
    wr32(out + kAneCreateOutProcedures, 1);
    trace_blob(c, r, "out", out, sizeof out);
    if (c->t.copy_out(c->t.ctx, r->request_id, out_addr, out, sizeof out)) { snprintf(reason, sizeof reason, "cannot write the create output"); drop_program(p); p = NULL; goto done; }
    p->handle = c->next_handle++; p->route = ri;
    status = kAneOK;
done:
    free(args);
    if (ri >= 0) snprintf(c->route[ri].reason, sizeof c->route[ri].reason, "%s", reason);
    say(c, "create pid=%d process=%s id=%.16s status=0x%x handle=0x%llx %s", r->pid, r->process, cache_id, status, p ? (unsigned long long)p->handle : 0ull, reason);
    c->t.complete(c->t.ctx, r->request_id, status, NULL, 0);
}

// The open reply: the caller's bytes with the fields the reference driver was seen to set (measured on a Mac; the
// meaning of most of them is not known yet, which fields the client needs is a live check).
static void open_reply(const AHRequest *r, uint8_t *out)
{
    memset(out, 0, kAneOpenBytes);
    memcpy(out, r->inl, r->struct_in < kAneOpenBytes ? r->struct_in : kAneOpenBytes);
    wr32(out + 0x48, 0x20); wr32(out + 0x4c, 0x10000); wr32(out + 0x54, 1); wr32(out + 0x58, 9); wr32(out + 0x64, 4);
    out[0x79] = 1; out[0x7a] = 1;
    wr64(out + 0x80, 0x161e0);
    out[kAneOpenReplyRegularState] = r->path == kAnePathRegular;      // 1 for the daemon, 0 for an application whatever it sent (the Mac driver's reply)
}

// Populate: fill the client's description buffer for a program made by create (layout in aneabi.h). Symbols in the
// order the requests index them; descriptors stay zero (the daemon reads two alignment flags in them, both 0).
static void populate(AHCore *c, const AHRequest *r)
{
    uint8_t out[kAneCreateOutBytes], *buf = NULL;
    uint32_t status = kAneBadArgument;
    const char *why = "";
    Program *p = NULL;
    if (r->struct_in < kAneDirBytes || rd64(r->inl + kAneDirOutLen) < kAneCreateOutBytes) { why = "no directory"; goto done; }
    if (c->t.copy_in(c->t.ctx, r->request_id, rd64(r->inl + kAneDirOutAddr), out, sizeof out)) { why = "cannot read the create output"; goto done; }
    trace_blob(c, r, "args", out, sizeof out);
    p = find_program(c, rd64(out + kAneCreateOutHandle));
    if (!p) { why = "unknown program handle"; goto done; }
    const uint64_t addr = rd64(out + kAneCreateOutBuffer), cap = rd64(out + kAneCreateOutBufferBytes);
    const size_t need = (size_t)(p->n_in + p->n_out) * kAneTensorBytes + kAneProcBytes;
    if (!addr || cap < need) { why = "description buffer absent or short"; goto done; }
    buf = calloc(1, need);
    if (!buf) { status = kAneNoMemory; why = "out of memory"; goto done; }
    for (int side = 0; side < 2; side++) {
        const int n = side ? p->n_out : p->n_in;
        uint8_t *base = buf + (side ? (size_t)p->n_in * kAneTensorBytes : 0);
        for (int i = 0; i < n; i++) {
            const AGPort port = side ? ag_output(p->graph, p->out_port[i]) : ag_input(p->graph, p->in_port[i]);
            const uint64_t span = (uint64_t)port.plane_stride * (uint64_t)(port.c / port.interleave);     // the whole surface the strides describe
            wr32(base + 4 * (size_t)i, span <= UINT32_MAX ? (uint32_t)span : UINT32_MAX);
            snprintf((char *)base + (size_t)n * kAneTensorNames + (size_t)i * kAneNameBytes, kAneNameBytes, "%s", port.name);
        }
    }
    uint8_t *proc = buf + (size_t)(p->n_in + p->n_out) * kAneTensorBytes;
    snprintf((char *)proc, kAneNameBytes, "%s", ag_network_name(p->graph));
    wr32(proc + kAneProcId, 0);
    for (int i = 0; i < p->n_in; i++) wr32(proc + kAneProcInputs + 4 * (size_t)i, (uint32_t)i);
    wr32(proc + kAneProcInputCount, (uint32_t)p->n_in);
    for (int i = 0; i < p->n_out; i++) wr32(proc + kAneProcOutputs + 4 * (size_t)i, (uint32_t)i);
    wr32(proc + kAneProcOutputCount, (uint32_t)p->n_out);
    trace_blob(c, r, "out", buf, need);
    if (c->t.copy_out(c->t.ctx, r->request_id, addr, buf, (uint32_t)need)) { status = kAneInternal; why = "cannot write the description buffer"; goto done; }
    status = kAneOK;
done:
    free(buf);
    say(c, "populate pid=%d process=%s status=0x%x handle=0x%llx %s", r->pid, r->process, status, p ? (unsigned long long)p->handle : 0ull, why);
    c->t.complete(c->t.ctx, r->request_id, status, NULL, 0);
}

static void request(AHCore *c, const AHRequest *r)
{
    uint8_t reply[kAneReqReplyBytes];
    AHSurface map[kAneReqMaxSurfaces];
    int n_map = 0;
    uint32_t status = kAneBadArgument;
    char why[160] = "", err[200] = "";
    float **in = NULL, **out = NULL;
    Program *p = NULL;
    int no_wait = 0;
    uint64_t callback = 0, refcon = 0;
    const double t0 = now_ms();
    if (r->struct_in < kAneReqBytes || r->struct_out < kAneReqReplyBytes) { snprintf(why, sizeof why, "request sizes %u / %u", r->struct_in, r->struct_out); goto done; }
    p = find_program(c, rd64(r->inl + kAneReqHandle));
    if (!p) { snprintf(why, sizeof why, "unknown program handle"); goto done; }
    // Scalar 0 says whether the caller waits in the call (1) or wants a completion message (0).
    no_wait = r->scalar_in_count >= 1 && !r->scalar_in[0];
    for (int i = 0; no_wait && i < kMaxClients; i++) if (c->client[i].id == r->client_id) { callback = c->client[i].callback; refcon = c->client[i].refcon; }
    if (no_wait && (!callback || !c->t.complete_async)) { status = kAneUnsupported; snprintf(why, sizeof why, "request without wait, and no completion target from its open"); goto done; }
    const uint32_t nin = rd32(r->inl + kAneReqInputCount), nout = rd32(r->inl + kAneReqOutputCount);
    if (nin != (uint32_t)p->n_in || nout < 1 || nout > (uint32_t)p->n_out) { snprintf(why, sizeof why, "request has %u inputs, %u outputs; program %d, %d", nin, nout, p->n_in, p->n_out); goto done; }
    in = calloc((size_t)p->n_in + 1, sizeof *in); out = calloc((size_t)p->n_out + 1, sizeof *out);
    if (!in || !out) { status = kAneNoMemory; goto done; }
    // Map every surface and check that the tensor fits before touching it.
    for (uint32_t k = 0; k < nin + nout; k++) {
        const int is_out = k >= nin;
        const uint32_t id = rd32(r->inl + kAneReqSurfaceIds + 4 * k), sym = rd32(r->inl + kAneReqSymbolIndices + 4 * k);
        if (sym >= (uint32_t)(is_out ? p->n_out : p->n_in)) { snprintf(why, sizeof why, "symbol index %u", sym); goto done; }
        const int port = is_out ? p->out_port[sym] : p->in_port[sym];
        float **slot = is_out ? &out[port] : &in[port];
        if (*slot) { snprintf(why, sizeof why, "symbol %u named twice", sym); goto done; }
        const AGPort tp = is_out ? ag_output(p->graph, port) : ag_input(p->graph, port);
        if (c->t.map_surface(c->t.ctx, r->request_id, id, is_out, &map[n_map])) { snprintf(why, sizeof why, "surface for %s not mapped", tp.name); goto done; }
        const AHSurface *s = &map[n_map++];
        const uint64_t span = tensor_span(tp);
        if (s->base_offset > s->length || span > s->length - s->base_offset) { snprintf(why, sizeof why, "surface for %s holds %llu bytes, tensor needs %llu", tp.name, (unsigned long long)(s->length - (s->base_offset > s->length ? s->length : s->base_offset)), (unsigned long long)span); goto done; }
        *slot = malloc((size_t)tp.c * tp.h * tp.w * sizeof(float));
        if (!*slot) { status = kAneNoMemory; goto done; }
        if (!is_out) {
            const uint8_t *b = (const uint8_t *)s->base + s->base_offset;
            const size_t step = (size_t)tp.interleave * tp.elem_bytes;
            for (int ch = 0; ch < tp.c; ch++) for (int y = 0; y < tp.h; y++) {
                const uint8_t *row = b + elem_at(tp, ch, y, 0);
                float *dst = *slot + ((size_t)ch * tp.h + y) * tp.w;
                if (tp.elem_bytes == 1) for (int x = 0; x < tp.w; x++) dst[x] = (float)row[step * x];
                else for (int x = 0; x < tp.w; x++) { _Float16 v; memcpy(&v, row + step * x, 2); dst[x] = (float)v; }
            }
        }
    }
    // Outputs the request did not name are still computed (into scratch) so that one run serves any subset.
    for (int i = 0; i < p->n_out; i++) if (!out[i]) {
        const AGPort tp = ag_output(p->graph, i);
        out[i] = malloc((size_t)tp.c * tp.h * tp.w * sizeof(float));
        if (!out[i]) { status = kAneNoMemory; goto done; }
    }
    if (ag_run(p->graph, (const float *const *)in, out, 1, err, sizeof err)) { snprintf(why, sizeof why, "run: %.140s", err); status = kAneInternal; goto done; }
    for (uint32_t k = nin; k < nin + nout; k++) {
        const int port = p->out_port[rd32(r->inl + kAneReqSymbolIndices + 4 * k)];
        const AGPort tp = ag_output(p->graph, port);
        uint8_t *b = (uint8_t *)map[k].base + map[k].base_offset;
        for (int ch = 0; ch < tp.c; ch++) for (int y = 0; y < tp.h; y++) {
            uint8_t *row = b + elem_at(tp, ch, y, 0);
            const float *src = out[port] + ((size_t)ch * tp.h + y) * tp.w;
            for (int x = 0; x < tp.w; x++) { const _Float16 v = (_Float16)src[x]; memcpy(row + 2 * x, &v, 2); }
        }
    }
    status = kAneOK;
done:
    for (int i = 0; i < n_map; i++) c->t.unmap(c->t.ctx, map[i].token);
    if (p) {
        for (int i = 0; in && i < p->n_in; i++) free(in[i]);
        for (int i = 0; out && i < p->n_out; i++) free(out[i]);
        Route *rt = &c->route[p->route];
        rt->requests++; rt->last_ms = now_ms() - t0;
        if (status != kAneOK) rt->failed_requests++;
    }
    free(in); free(out);
    if (status != kAneOK) say(c, "request pid=%d process=%s status=0x%x %s", r->pid, r->process, status, why);
    const uint64_t txn = r->struct_in >= kAneReqBytes ? rd64(r->inl + kAneReqTransaction) : 0, handle = r->struct_in >= kAneReqBytes ? rd64(r->inl + kAneReqHandle) : 0;
    if (status == kAneOK && no_wait) {
        uint64_t args[kAneAsyncArgs] = {0};
        args[kAneAsyncEvent] = 0;
        args[kAneAsyncTransactionLow] = txn & 0xffffffffu; args[kAneAsyncTransactionHigh] = txn >> 32;
        args[kAneAsyncHandleHigh] = handle >> 32; args[kAneAsyncHandleLow] = handle & 0xffffffffu;
        args[kAneAsyncState] = kAneReqStateDone; args[kAneAsyncFlags] = 1; args[11] = 5; args[12] = 5;
        trace_blob(c, r, "async", args, sizeof args);
        if (c->t.complete_async(c->t.ctx, r->request_id, callback, refcon, args, kAneAsyncArgs)) say(c, "request pid=%d process=%s: completion message not sent", r->pid, r->process);
    } else if (status == kAneOK) {
        // The reply as the reference driver fills it (transaction and handle echoed, the flags word and the two
        // trailing bytes as a Mac sent them), with the state word this OS version's library accepts.
        memset(reply, 0, sizeof reply);
        wr64(reply + kAneReqReplyTransaction, txn);
        wr64(reply + kAneReqReplyHandle, handle);
        wr32(reply + kAneReqReplyFlags, 1); wr32(reply + kAneReqReplyState, kAneReqStateDone); reply[0x39] = 5; reply[0x3a] = 5;
        trace_blob(c, r, "reply", reply, sizeof reply);
        c->t.complete(c->t.ctx, r->request_id, kAneOK, reply, sizeof reply);
    } else {
        c->t.complete(c->t.ctx, r->request_id, status, NULL, 0);
    }
}

static void handle(AHCore *c, const AHRequest *r);

void ah_handle(AHCore *c, const AHRequest *r)
{
    c->tracing = c->trace_left > 0;
    if (c->tracing) {
        c->trace_left--; c->trace_seq++;
        trace_blob(c, r, "in", r->inl, r->struct_in);
        say(c, "trace %04u path=%u selector=%u in=0x%x out=0x%x scalars=%u [%llx %llx] pid=%d process=%s", c->trace_seq, r->path, r->selector, r->struct_in,
            r->struct_out, r->scalar_in_count, (unsigned long long)r->scalar_in[0], (unsigned long long)r->scalar_in[1], r->pid, r->process);
    }
    handle(c, r);
    c->tracing = 0;
}

static void handle(AHCore *c, const AHRequest *r)
{
    uint8_t out[kAneOpenBytes];
    if (r->path == kAnePathDirect && r->selector == kAneDirRequest) { request(c, r); return; }
    if (r->path == kAnePathRegular && r->selector == kAneRegCreate) { create(c, r); return; }
    if (r->selector == 0 && r->struct_out == kAneOpenBytes && r->struct_in <= kAneOpenBytes) {     // open on either path
        if (r->path == kAnePathDirect && r->struct_in >= 8 && !find_program(c, rd64(r->inl + kAneOpenHandle))) {
            say(c, "open pid=%d process=%s: unknown program handle", r->pid, r->process);
            c->t.complete(c->t.ctx, r->request_id, kAneBadArgument, NULL, 0);
            return;
        }
        if (r->path == kAnePathDirect) remember_client(c, r);
        open_reply(r, out);
        trace_blob(c, r, "reply", out, sizeof out);
        c->t.complete(c->t.ctx, r->request_id, kAneOK, out, sizeof out);
        return;
    }
    if (r->selector == 1 && !r->struct_out) { c->t.complete(c->t.ctx, r->request_id, kAneOK, NULL, 0); return; }   // close
    if (r->path == kAnePathRegular && r->selector == kAneRegPopulate) { populate(c, r); return; }
    if (r->path == kAnePathRegular && (r->selector == kAneRegPrepare || r->selector == kAneRegUnprepare) && r->struct_in == kAnePrepareBytes &&
        (r->struct_out == kAnePrepareBytes || !r->struct_out)) {
        // Nothing to prepare on our side: the program is ready after create. The reply echoes the caller's bytes and
        // names no intermediate buffer (0).
        uint8_t reply[kAnePrepareBytes];
        const Program *p = find_program(c, rd64(r->inl + kAnePrepareHandle));
        memcpy(reply, r->inl, sizeof reply);
        wr64(reply + kAnePrepareReplyBuffer, 0);
        say(c, "%s pid=%d process=%s handle=0x%llx %s", r->selector == kAneRegPrepare ? "prepare" : "unprepare", r->pid, r->process,
            (unsigned long long)rd64(r->inl + kAnePrepareHandle), p ? "" : "unknown program handle");
        if (p && r->struct_out) trace_blob(c, r, "reply", reply, sizeof reply);
        c->t.complete(c->t.ctx, r->request_id, p ? kAneOK : kAneBadArgument, p && r->struct_out ? reply : NULL, p && r->struct_out ? sizeof reply : 0);
        return;
    }
    if (r->path == kAnePathRegular && r->selector == kAneRegStatus && r->struct_out == kAneStatusBytes) {
        uint8_t status[kAneStatusBytes] = {0};       // the one field the client reads (u32 at 0x10, a device subtype) stays 0
        c->t.complete(c->t.ctx, r->request_id, kAneOK, status, sizeof status);
        return;
    }
    if (r->path == kAnePathRegular && r->selector == kAneRegDestroy && r->struct_in >= 8) {
        Program *p = find_program(c, rd64(r->inl));
        if (p) drop_program(p);
        c->t.complete(c->t.ctx, r->request_id, p ? kAneOK : kAneBadArgument, NULL, 0);
        return;
    }
    // Everything else is not implemented yet: say so to the caller and leave a line that names the call.
    say(c, "unhandled path=%u selector=%u in=0x%x out=0x%x pid=%d process=%s", r->path, r->selector, r->struct_in, r->struct_out, r->pid, r->process);
    c->t.complete(c->t.ctx, r->request_id, kAneUnsupported, NULL, 0);
}
