// SPDX-License-Identifier: BSD-2-Clause-Patent
// Nothing here waits for a computation or for a file. A create's files are read by another thread (anereader.h), which has
// the Reading to itself until ah_poll takes it back. A create that needs the runtime's answer and every request stay pending while a
// child works on them; ah_poll takes the children's results and completes them. A request keeps its surfaces mapped until
// then, so its inputs can be read again when a child is lost.
//
// Where a request runs: on the DSP when our translation covers the program and the session is up, else in the CPU child
// for proven programs; and in the CPU child for a procedure whose measured CPU run is clearly faster than its measured DSP
// run. A program whose run did not come back from there is run once more, alone, in the second CPU child, which also makes
// every first run: a file that brings the runtime down does so among other unproven files only.
#include "anecore.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#include "aneabi.h"
#include "anecache.h"
#include "anecpu.h"
#include "anegraph.h"
#include "anegraph_flat.h"
#include "anemil.h"
#include "anereader.h"
#ifdef PIANO_ANE_SELFCHECK
#include "tests/anecompare.h"
#endif

enum { kLongestRun = 600 };          // seconds: the transport lets no caller wait longer
enum { kMaxPrograms = 256, kMaxRoutes = 512, kMaxClients = 64, kCopyBytes = 1 << 20 };
enum { kMostGraphs = 6, kRecent = 4 };      // configurations of one program that are held for the DSP; that are remembered for its next load

enum { kNowhere, kCPU, kDSP };
enum { kFromGraph, kFromMil, kFromCompiled };       // the compiler's input graph, an ML Program's model.mil, a compiled file
enum { kWorkers = 3, kProven = 0, kProof = 1, kSession = 2 };      // the CPU children, the DSP's

typedef struct {
    char cache_id[130];
    char source[1100];
    char reason[200];                // empty = served
    int origin;                      // where its tensors were read (kFrom...)
    char compiled[128];              // a program compiled ahead of time: its compiled file's name
    unsigned creates, requests, failed_requests;
    double last_ms;
    int place;                       // where the last request ran
    unsigned ran[3];                 // requests by place, and the seconds they computed
    double seconds[3];
    unsigned fallbacks;              // runs the DSP failed and the CPU repeated (they count as the CPU's)
    unsigned repeats;                // runs the CPU child failed and the second one repeated
    AWInfo dsp;                      // the DSP state at the last request
    char because[200];               // why the last request ran on the CPU
    AWHold dsp_hold;
    AWHold proof;                    // failures that say nothing certain about the program: a child that ended or hung
    int recent[kRecent];             // of a program with configurations: the ones asked for last, + 1
} Route;

// One procedure: a configuration of the network with its own tensors.
typedef struct {
    ACWork work, proof;              // the same work for the two CPU children
    AWProgram *cpu, *alone;
    int first_in, first_out;         // its first symbols
    AWHold hold;                     // failures in this procedure alone (its own proven-child program)
    double cpu_ms, dsp_ms;           // steady time of a run on each side, measured; 0 = not measured yet
    int prefer_cpu;                  // both measured and the CPU clearly faster: its requests go to the CPU child
    AGGraph *graph;                  // our own reading, for the DSP. NULL: the CPU computes it
    int *graph_in, *graph_out;       // graph port of each tensor
    AWProgram *dsp;                  // NULL without a DSP or a graph
    int asked;                       // its graph is being read, or was: once, whatever came of it
    unsigned used;                   // when it was asked for last, by the program's count
    int warming;
    char because[200];               // why it has no graph
} Procedure;

struct Work;
typedef struct Program {
    uint64_t handle;                 // 0 = not known to the clients (yet, or any more)
    int used, users;                 // users: work that still needs it
    APProgram ports;
    ACNetwork network;
    char entry[130];                 // its entry in the store, held (anestore.h) as the network's folder is
    Procedure *proc;
    int n_in, n_out;                 // symbols of all procedures
    int least;                       // the procedure with the smallest inputs
    int route;
    char *folder;                    // of a program with configurations: its entry's path. Their graphs are read when they are asked
    ASRights rights;                 // for (translate()), with the rights of the process that loaded the program
    unsigned uses;                   // requests taken
    unsigned served;                 // requests answered
    int place;                       // where the last one ran
} Program;

// Something pending. call is first: the children's functions get it back as this.
typedef struct Work {
    AWCall call;
    AHCore *c;
    Program *p;
    struct Work *next;
    int kind, proc;
    AHRequest r;                     // r.inl points to our copy
    int open;                        // the caller has no answer yet
    double since, extended;
    int traced;                      // its number in the trace, 0 = not traced
    // a create
    uint64_t out_addr;
    int fail_valid, fail_result;     // the first procedure whose proof failed, with its result and text
    char fail_text[200];
    // a request
    AHSurface *map;                  // inputs, then outputs, in the request's order
    int *port, n_in, n_out;          // the tensor of each
    int no_wait;
    int first_cpu;                   // a configuration's first-load request: the CPU ran it while its graph is translated
    uint64_t callback, refcon;
    int stage;
    char because[200];
    float *kept; double kept_s;      // self check: the DSP's outputs and time
    uint8_t inl[];
} Work;
enum { kCreate, kRequest, kWarm };

// The file work of a create: what the reader's thread needs, and what it found.
typedef struct {
    ARJob job;
    Work *w;                         // not the thread's
    ASConfig store;
    ASClient client;
    char identity[kAneCreateArgsIdentityText + 1], cache_id[130];
    int want_graph, failed;          // want_graph: there is a DSP
    int first;                       // of a program with configurations: the one to read now, -1: none
    char folder[1700];               // its entry's path
    int compiled;                    // compiled ahead of time (as_resolve)
    char reason[200], source[1100], because[200];
    APProgram ports;
    ACNetwork network;
    AGGraph *graph;
    ASOpened opened;                 // the identity the kernel reported while the model's files were opened (as_open_model)
    char program_file[kAneCreateArgsText];   // NUL-terminated (create); the last member, so that a sanitizer sees a read past it
} Reading;

// The graph of one configuration, read while the program is in use.
typedef struct {
    ARJob job;
    Program *p;                      // not the thread's
    int proc;
    char key[130], folder[1700], name[128];
    ASRights rights;
    ASOpened opened;
    ASConfig store;
    AGGraph *graph;
    char because[200];
} Translating;

typedef struct { ARJob job; ASConfig store; } Cleaning;

struct AHCore {
    AHTransport t;
    ASConfig store;
    FILE *log;
    AWorker *worker[kWorkers];
    AReader *reader;
    int cleaning;                    // the store is being cleaned
    double proof_limit, dsp_limit, cpu_limit;
    Program prog[kMaxPrograms];
    Route route[kMaxRoutes];
    int n_routes;
    Work *work;
    uint64_t next_handle;
    char trace_dir[512];
    char cache_path[1100];           // <store>/cache, the persistent compiled-graph and packed-plan cache
    unsigned trace_left, trace_seq;
    int tracing;                     // the number of the call being handled, 0 = not traced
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
    snprintf(path, sizeof path, "%s/%04u-p%u-s%u-%s.bin", c->trace_dir, (unsigned)c->tracing, r->path, r->selector, what);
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

// ---- programs

static void *zeroed(size_t n, size_t size) { return calloc(n ? n : 1, size); }

static void drop_graph(Procedure *q)
{
    aw_remove(q->dsp); ag_free(q->graph); free(q->graph_in); free(q->graph_out);
    q->dsp = NULL; q->graph = NULL; q->graph_in = q->graph_out = NULL; q->asked = 0;
}

static void free_program(Program *p)
{
    for (int i = 0; p->proc && i < p->ports.n_proc; i++) { drop_graph(&p->proc[i]); aw_remove(p->proc[i].cpu); aw_remove(p->proc[i].alone); }
    free(p->folder); free(p->proc);
    ap_free(&p->ports);
    ac_release(&p->network);
    if (p->entry[0]) as_release(p->entry);
    memset(p, 0, sizeof *p);
}

// The clients do not know it any more; it goes when the last work with it is done.
static void drop_program(Program *p)
{
    p->handle = 0;
    if (!p->users) free_program(p);
}
static void leave(Program *p) { if (!--p->users && !p->handle) free_program(p); }

static Program *new_program(AHCore *c)
{
    for (int i = 0; i < kMaxPrograms; i++) if (!c->prog[i].used) { c->prog[i].used = 1; return &c->prog[i]; }
    return NULL;
}

// What programs left in the store is looked at after a create that added to it, one look at a time.
static void clean(ARJob *job) { as_clean(&((Cleaning *)job)->store); }
static void drop_cleaning(ARJob *job) { free(job); }
static void clean_store(AHCore *c)
{
    Cleaning *k = as_grown() && !c->cleaning ? calloc(1, sizeof *k) : NULL;
    if (!k) return;
    *k = (Cleaning){.job = {.key = "", .work = clean, .drop = drop_cleaning}, .store = c->store};
    c->cleaning = 1;
    ar_add(c->reader, &k->job);
}

static uint64_t ram_bytes(void) { uint64_t v = 0; size_t n = sizeof v; return sysctlbyname("hw.memsize", &v, &n, NULL, 0) ? 0 : v; }

AHCore *ah_create(const AHTransport *t, const ASConfig *store, const AHChildren *children, FILE *log)
{
    static const char *const names[kWorkers] = {"cpu", "cpu-proof", "dsp"};
    AHCore *c = calloc(1, sizeof *c);
    char root[1024];
    if (!c) return NULL;
    c->t = *t; c->store = *store; c->log = log;
    c->next_handle = 0x00a10001;
    c->proof_limit = children->proof_limit_s > 0 ? children->proof_limit_s : 60;
    c->dsp_limit = children->dsp_limit_s > 0 ? children->dsp_limit_s : 3;
    c->cpu_limit = children->cpu_limit_s > 0 ? children->cpu_limit_s : 10;
    if (ac_root(store, root, sizeof root)) { say(c, "store folder %s cannot be made", store->store_root); free(c); return NULL; }
    snprintf(c->cache_path, sizeof c->cache_path, "%s/cache", store->store_root);
    {
        const ACConfig cc = {.root = c->cache_path, .version = store->cache_version, .limit = store->cache_limit};
        (void)acache_maint(&cc);                 // a new build's first start drops the old version's entries
    }
    if (!(c->reader = ar_create())) { say(c, "no thread to read files"); free(c); return NULL; }
    clean_store(c);
    static const char *const plain[] = {"HOME=/var/empty", "PATH=/usr/bin:/bin", NULL};
    for (int i = 0; i < kWorkers; i++) {
        const char *path = i == kSession ? children->dsp : children->cpu;
        AWConfig w = {.name = names[i], .child = path};
        if (!path) continue;
        w.env = children->env ? children->env : plain;
        if (i == kSession) {
            // The FastRPC port's tables hold 128 buffers; the driver allows an eighth of the RAM.
            w.max_programs = 24;
            w.budget = ram_bytes() / 16;
            // While the child lives the DSP never sleeps (its power vote); ended, it sleeps at once (tablet, R8b). An end
            // and a start cost one request on the CPU and one rebuild, about 0.5 s of work; 30 s is where staying awake
            // costs about as much (DESIGN-helper-kit14-1224.md, B.2). A request that finds the child idle runs on the CPU;
            // a second one within 30 s of it starts the child again, so a client that asks more rarely leaves the DSP asleep.
            // After a loss the first request past the retry delay starts it (never the clock alone).
            w.idle_s = 30;
            w.args[0] = c->cache_path;
            w.args[1] = store->cache_version ? store->cache_version : acache_default_version();
        } else {
            w.args[0] = root;
            w.confined = w.on_demand = w.patient = 1;
            w.lanes = i == kProven ? 3 : 1;
            w.retry_s = 0.5; w.retry_max_s = i == kProven ? 60 : 5;       // a lost child is most likely one program's doing
            w.forget = 1;
            w.budget = ram_bytes() / 8;
            if (i == kProof) w.release_s = 0.01;
        }
        if (children->tune) children->tune(&w);
        c->worker[i] = aw_create(&w, log);
    }
    return c;
}

int ah_dsp_outlook(const AHCore *c) { return aw_outlook(c->worker[kSession]); }

static const char *route_label(const Route *r)
{
    return r->reason[0] ? "refused" : r->origin == kFromMil ? "mil-source" : r->origin == kFromCompiled ? "compiled" : "input-graph";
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

// The completion target the client's open named (0: none known).
static void target(const AHCore *c, const AHRequest *r, uint64_t *callback, uint64_t *refcon)
{
    for (int i = 0; i < kMaxClients; i++) if (c->client[i].id == r->client_id) { *callback = c->client[i].callback; *refcon = c->client[i].refcon; }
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
    static const char *const place[] = {"-", "cpu", "dsp"};
    for (int i = 0; i < kWorkers; i++) aw_write_state(c->worker[i], out);
    ar_write_state(c->reader, out);
    for (int i = 0; i < c->n_routes; i++) {
        const Route *r = &c->route[i];
        fprintf(out, "route=%s creates=%u requests=%u failed=%u last_ms=%.2f ran=%s dsp=%u/%.3f cpu=%u/%.3f fallbacks=%u repeats=%u dsp_bytes=%llu dsp_nodes=%d/%d id=%.16s source=%s%s%s%s%s\n",
                route_label(r), r->creates, r->requests, r->failed_requests, r->last_ms, place[r->place], r->ran[kDSP], r->seconds[kDSP], r->ran[kCPU], r->seconds[kCPU],
                r->fallbacks, r->repeats, (unsigned long long)r->dsp.bytes, r->dsp.device_nodes, r->dsp.nodes, r->cache_id, r->source, r->reason[0] ? " reason=" : "", r->reason,
                r->because[0] ? " cpu_because=" : "", r->because);
    }
}

void ah_reason(const AHCore *c, const char *cache_id, char *out, size_t len)
{
    snprintf(out, len, "%s", "");
    for (int i = 0; i < c->n_routes; i++) if (!strcmp(c->route[i].cache_id, cache_id)) snprintf(out, len, "%s", c->route[i].reason);
}

// ---- pending work

static Work *new_work(AHCore *c, const AHRequest *r, int kind, Program *p)
{
    Work *w = calloc(1, sizeof *w + (r ? r->struct_in : 0));
    if (!w) return NULL;
    w->c = c; w->kind = kind; w->p = p;
    if (p) p->users++;
    if (r) {
        w->r = *r; w->r.inl = w->inl;
        if (r->struct_in) memcpy(w->inl, r->inl, r->struct_in);
        w->open = 1;
    }
    w->traced = c->tracing;
    w->since = w->extended = aw_now();
    w->next = c->work; c->work = w;
    return w;
}

static void free_work(Work *w)
{
    AHCore *c = w->c;
    for (Work **at = &c->work; *at; at = &(*at)->next) if (*at == w) { *at = w->next; break; }
    if (w->p) leave(w->p);
    free(w->map); free(w->port); free(w->kept); free(w);
}

static void complete(AHCore *c, const AHRequest *r, uint32_t status, const void *out, uint32_t len) { c->t.complete(c->t.ctx, r->request_id, status, out, len); }

// A caller's memory, in pieces the transport takes.
static int copy_out(AHCore *c, const AHRequest *r, uint64_t address, const uint8_t *from, size_t len)
{
    for (size_t at = 0; at < len; at += kCopyBytes) {
        const size_t part = len - at < kCopyBytes ? len - at : kCopyBytes;
        if (c->t.copy_out(c->t.ctx, r->request_id, address + at, from + at, (uint32_t)part)) return -1;
    }
    return 0;
}

// ---- create

static double input_count(const APProcedure *q)
{
    double n = 0;
    for (int i = 0; i < q->n_in; i++) n += (double)ap_net_count(&q->port[i]);
    return n;
}

static AGGraph *read_configuration(const char *entry, const char *name, const AGOpeners *openers, char *because, size_t n)
{
    char table[1800], err[200] = "";
    snprintf(table, sizeof table, "%s/%s", entry, kAGTableName);
    AGGraph *g = ag_load_table(table, name, openers, err, sizeof err);
    if (!g) snprintf(because, n, "not translated: %.170s", err);
    return g;
}

// On a reader's thread: everything a program needs from files.
static void read_program(ARJob *job)
{
    Reading *r = (Reading *)job;
    char cache[1100], entry[1700], err[200] = "", net[1100] = "";
    snprintf(cache, sizeof cache, "%s/cache", r->store.store_root);
    const AGOpeners openers = {as_open_weights, as_open_model, &r->client.rights, cache, r->store.cache_version, r->store.cache_limit};
    as_hold(r->cache_id);
    const int how = as_resolve(&r->store, r->cache_id, &r->client, entry, sizeof entry, r->source, sizeof r->source, err, sizeof err);
    if (how == 1) {
        // Compiled ahead of time: the network beside the compiled file is its source; the CPU child's proof shows that it
        // is the same program (the same tensors with the same shapes in every configuration), or it is refused.
        r->compiled = 1;
        r->failed = ap_read_compiled(r->source, &openers, &r->ports, net, sizeof net, err, sizeof err);
        if (net[0]) snprintf(r->source, sizeof r->source, "%s", net);
    } else if (!(r->failed = how)) {
        as_used(entry);
        r->failed = ap_read(entry, &openers, &r->ports, err, sizeof err);
    }
    if (!r->failed) r->failed = ac_prepare(&r->store, r->source, &r->client.rights, &r->ports, &r->network, err, sizeof err);
    if (r->failed) { snprintf(r->reason, sizeof r->reason, "%.180s", err); return; }
    if (r->network.refused[0]) { r->failed = 1; snprintf(r->reason, sizeof r->reason, "the system runtime: %.170s", r->network.refused); return; }
    // Our own reading of the network, for the DSP. Without it (the reason goes to the route) the program runs on the CPU.
    if (!r->want_graph) return;
    if (r->compiled) snprintf(r->because, sizeof r->because, "not translated: compiled ahead of time");
    else if (r->ports.n_proc != 1 && r->ports.is_mil) {
        // Every configuration is a graph of its own. The one the program was asked for last time is read now, any other when
        // it is asked for: a text recognizer has 22, and a line of text uses one.
        snprintf(r->folder, sizeof r->folder, "%s", entry);
        if (r->first >= 0 && r->first < r->ports.n_proc) r->graph = read_configuration(entry, r->ports.proc[r->first].name, &openers, r->because, sizeof r->because);
    } else if (r->ports.n_proc != 1) snprintf(r->because, sizeof r->because, "not translated: %d configurations", r->ports.n_proc);
    else if (!(r->graph = ag_load_with(entry, &openers, err, sizeof err))) snprintf(r->because, sizeof r->because, "not translated: %.170s", err);
}

static void drop_reading(ARJob *job)
{
    Reading *r = (Reading *)job;
    ag_free(r->graph);
    ap_free(&r->ports);
    ac_release(&r->network);
    as_release(r->cache_id);
    free(r);
}

// The program's procedures, as work for the CPU children. 0, or -1 with the reason.
static int add_procedures(AHCore *c, Program *p, char *why, size_t n)
{
    if (!(p->proc = zeroed((size_t)p->ports.n_proc, sizeof *p->proc))) { snprintf(why, n, "out of memory"); return -1; }
    for (int i = 1; i < p->ports.n_proc; i++) if (input_count(&p->ports.proc[i]) < input_count(&p->ports.proc[p->least])) p->least = i;
    for (int i = 0; i < p->ports.n_proc; i++) {
        Procedure *q = &p->proc[i];
        APProcedure *a = &p->ports.proc[i];
        q->work = (ACWork){&p->network, &p->ports, a, 0};
        q->proof = (ACWork){&p->network, &p->ports, a, i == p->least};
        q->first_in = p->n_in; q->first_out = p->n_out;
        p->n_in += a->n_in; p->n_out += a->n_out;
        const AWSpec plain = ac_spec(&q->work, c->proof_limit), first = ac_spec(&q->proof, c->proof_limit);
        q->cpu = aw_add(c->worker[kProven], &plain, &q->hold);
        q->alone = aw_add(c->worker[kProof], &first, NULL);
        if (!q->cpu || !q->alone) { snprintf(why, n, "no CPU child"); return -1; }
    }
    return 0;
}

static int graph_port(const AGGraph *g, const APPort *t)
{
    const int n = t->output ? ag_output_count(g) : ag_input_count(g);
    for (int i = 0; i < n; i++) {
        const AGPort p = t->output ? ag_output(g, i) : ag_input(g, i);
        if (!strcmp(p.name, t->name)) return (size_t)p.c * (size_t)p.h * (size_t)p.w == ap_count(t) ? i : -1;
    }
    return -1;
}

static void write_flat(void *ctx, void *block) { ag_flat_write(ctx, block); }

// After the proof, which says what shapes the outputs have.
static void add_dsp(AHCore *c, Program *p, Route *rt, int k)
{
    const APProcedure *q = &p->ports.proc[k];
    Procedure *at_k = &p->proc[k];
    AGGraph *g = at_k->graph;
    if (!g || at_k->dsp) return;
    int ok = ag_input_count(g) == q->n_in && ag_output_count(g) == q->n_out;
    at_k->graph_in = zeroed((size_t)q->n_in, sizeof *at_k->graph_in); at_k->graph_out = zeroed((size_t)q->n_out, sizeof *at_k->graph_out);
    for (int i = 0; ok && i < q->n_in + q->n_out; i++) {
        const int at = at_k->graph_in && at_k->graph_out ? graph_port(g, &q->port[i]) : -1;
        if (at < 0) ok = 0; else if (i < q->n_in) at_k->graph_in[i] = at; else at_k->graph_out[i - q->n_in] = at;
    }
    if (!ok) {
        snprintf(at_k->because, sizeof at_k->because, "not translated: its tensors differ");
        memcpy(rt->because, at_k->because, sizeof rt->because);
        ag_free(g); at_k->graph = NULL;
        return;
    }
    const AWSpec spec = {.job_bytes = ag_flat_bytes(g), .in_bytes = ag_flat_port(g, 0, q->n_in), .out_bytes = ag_flat_port(g, 1, q->n_out), .write_job = write_flat, .ctx = g, .build_limit_s = 3 * c->dsp_limit};
    at_k->dsp = aw_add(c->worker[kSession], &spec, &rt->dsp_hold);
}

// ---- the configurations of one program

static void read_one(ARJob *job)
{
    Translating *t = (Translating *)job;
    char cache[1100];
    snprintf(cache, sizeof cache, "%s/cache", t->store.store_root);
    const AGOpeners openers = {as_open_weights, as_open_model, &t->rights, cache, t->store.cache_version, t->store.cache_limit};
    t->graph = read_configuration(t->folder, t->name, &openers, t->because, sizeof t->because);
}
static void drop_translating(ARJob *job) { Translating *t = (Translating *)job; ag_free(t->graph); free(t); }

// Something of configuration k is still to be computed.
static int in_use(const AHCore *c, const Program *p, int k)
{
    for (const Work *w = c->work; w; w = w->next) if (w->p == p && w->proc == k && w->kind != kCreate) return 1;
    return 0;
}

// Has the graph of configuration k read; have_translated() takes it. Past kMostGraphs the one not asked for the longest goes.
static void translate(AHCore *c, Program *p, int k)
{
    Procedure *q = &p->proc[k];
    int held = 0, oldest = -1;
    if (!p->folder || q->asked || !c->worker[kSession] || aw_outlook(c->worker[kSession]) == -2) return;
    for (int i = 0; i < p->ports.n_proc; i++) {
        const Procedure *o = &p->proc[i];
        if (!o->asked || o->because[0]) continue;
        held++;
        if (o->graph && !in_use(c, p, i) && (oldest < 0 || o->used < p->proc[oldest].used)) oldest = i;
    }
    if (held >= kMostGraphs && oldest < 0) return;
    Translating *t = calloc(1, sizeof *t);
    if (!t) return;
    if (held >= kMostGraphs) drop_graph(&p->proc[oldest]);
    t->job = (ARJob){.key = t->key, .work = read_one, .drop = drop_translating};
    t->p = p; t->proc = k; t->rights = p->rights; t->rights.opened = &t->opened; t->store = c->store;
    memcpy(t->key, p->entry, sizeof t->key);
    snprintf(t->folder, sizeof t->folder, "%s", p->folder);
    snprintf(t->name, sizeof t->name, "%s", p->ports.proc[k].name);
    q->asked = 1;
    p->users++;
    ar_add(c->reader, &t->job);
}

static void warm_one(AHCore *c, Program *p, int k, AWProgram *to);
static void have_translated(AHCore *c, Translating *t)
{
    Program *p = t->p;
    Procedure *q = &p->proc[t->proc];
    if (t->graph) say(c, "graph cache id=%.16s proc=%d %s", c->route[p->route].cache_id, t->proc, ag_from_cache(t->graph) ? "hit" : "miss");
    if (t->opened.wrong) snprintf(q->because, sizeof q->because, "not translated: the identity its files were opened with");
    else if (!t->graph) memcpy(q->because, t->because, sizeof q->because);
    else if (p->handle) {
        q->graph = t->graph; t->graph = NULL;
        add_dsp(c, p, &c->route[p->route], t->proc);
        warm_one(c, p, t->proc, q->dsp);                      // so that the next request does not wait for the build
    }
    ag_free(t->graph);
    free(t);
    leave(p);
}

static void remember(Route *rt, int k)
{
    int i = 0;
    while (i < kRecent - 1 && rt->recent[i] != k + 1) i++;
    for (; i; i--) rt->recent[i] = rt->recent[i - 1];
    rt->recent[0] = k + 1;
}

// The end of a create, now or after the proof: why empty = served.
static const char kModelOpens[] = "model opens: ";       // a create's line about the identity its model files were opened with

static void end_create(AHCore *c, Work *w, uint32_t status, const char *why)
{
    Program *p = w->p;
    Route *rt = &c->route[p->route];
    char reason[200];
    // Every refusal of a program compiled ahead of time, whatever found it, is one kind (judge_sweep.py's NAMED); not the
    // identity the kernel gave for its files (have_read), which is no limit of the helper but a hazard.
    if (why[0] && rt->origin == kFromCompiled && strncmp(why, kModelOpens, sizeof kModelOpens - 1)) snprintf(reason, sizeof reason, "compiled ahead of time, no compiler input (%.60s): %s", rt->compiled, why);
    else snprintf(reason, sizeof reason, "%s", why);
    c->tracing = w->traced;
    if (!reason[0] && w->open) {
        uint8_t out[kAneCreateOutBytes] = {0};
        for (int k = 0; k < p->ports.n_proc; k++) add_dsp(c, p, rt, k);
        wr64(out + kAneCreateOutHandle, c->next_handle);
        wr32(out + kAneCreateOutInputs, (uint32_t)p->n_in);
        wr32(out + kAneCreateOutOutputs, (uint32_t)p->n_out);
        wr32(out + kAneCreateOutProcedures, (uint32_t)p->ports.n_proc);
        trace_blob(c, &w->r, "out", out, sizeof out);
        if (copy_out(c, &w->r, w->out_addr, out, sizeof out)) { snprintf(reason, sizeof reason, "cannot write the create output"); status = kAneUnsupported; }
        else p->handle = c->next_handle++;
        for (int i = 0; p->handle && p->folder && i < kRecent; i++) if (rt->recent[i] > 0 && rt->recent[i] <= p->ports.n_proc) translate(c, p, rt->recent[i] - 1);
    }
    snprintf(rt->reason, sizeof rt->reason, "%s", reason);
    say(c, "create pid=%d process=%s id=%.16s status=0x%x handle=0x%llx ms=%.0f %s%s", w->r.pid, w->r.process, rt->cache_id, reason[0] ? status : 0, (unsigned long long)p->handle,
        (aw_now() - w->since) * 1e3, reason[0] ? reason : route_label(rt), w->open ? "" : " (its caller is gone)");
    if (w->open) complete(c, &w->r, reason[0] ? status : kAneOK, NULL, 0);
    c->tracing = 0;
    free_work(w);
    clean_store(c);
}

static void proven(AWCall *call, int result, const char *text);

// The proof of a program: the runtime builds every procedure and runs the one with the smallest inputs once. They are one
// network with other shapes, building takes milliseconds, and a run of a large one seconds (w->proc counts from the
// smallest on). Then the end.
static int turn(const Program *p, int k) { return !k ? p->least : k <= p->least ? k - 1 : k; }
static int built_count(const Program *p)
{
    int n = 0;
    for (int i = 0; i < p->ports.n_proc; i++) n += !p->ports.proc[i].failed[0];
    return n;
}
static void prove_next(AHCore *c, Work *w)
{
    Program *p = w->p;
    Route *rt = &c->route[p->route];
    if (w->proc == p->ports.n_proc) {
        if (!built_count(p)) {                                  // no procedure built: refused as one procedure is
            char why[200];
            if (w->fail_valid) {
                if (w->fail_result == kAWRefused) ac_remember(&p->network, &p->ports, w->fail_text);
                else if (w->fail_result != kAWUnfit) {
                    double hold = 60;
                    for (int i = 0; i < rt->proof.failures && i < 3; i++) hold *= 10;
                    rt->proof.failures++; rt->proof.until = aw_now() + hold;
                }
                snprintf(why, sizeof why, "%s%.170s", w->fail_result == kAWUnfit ? "" : "the system runtime: ", w->fail_text);
                end_create(c, w, w->fail_result == kAWNoMemory ? kAneNoMemory : kAneUnsupported, why);
            } else {
                snprintf(why, sizeof why, "%.180s", p->ports.proc[0].failed);
                end_create(c, w, kAneUnsupported, why);
            }
            return;
        }
        if (!p->network.proven && ac_remember(&p->network, &p->ports, NULL)) say(c, "id=%.16s: its proof cannot be kept", rt->cache_id);
        p->network.proven = 1;
        rt->proof = (AWHold){0};
        end_create(c, w, kAneOK, "");
        return;
    }
    w->call = (AWCall){.done = proven};
    AWProgram *next = p->proc[turn(p, w->proc)].alone;
    if (aw_call(next, &w->call)) {
        char why[200];
        snprintf(why, sizeof why, "the CPU child: %.180s", aw_info(next).because);
        end_create(c, w, kAneInternal, why);
    }
}

static void proven(AWCall *call, int result, const char *text)
{
    Work *w = (Work *)call;
    AHCore *c = w->c;
    Program *p = w->p;
    Route *rt = &c->route[p->route];
    char why[200];
    if (result == kAWGood) {
        APProcedure *q = p->ports.proc, *least = &q[p->least];
        const int i = turn(p, w->proc++);
        q[i].seconds = i == p->least ? call->seconds : least->seconds * input_count(&q[i]) / input_count(least);        // enough for a time limit
        prove_next(c, w);
        return;
    }
    // What the runtime says about the network stays true, for every program made of it. That this program cannot use the
    // outputs (its strides) says nothing about others. An end or a hang may have had another cause: tried again later.
    snprintf(why, sizeof why, "%s%.170s", result == kAWUnfit ? "" : "the system runtime: ", text);
    if (p->ports.n_proc > 1) {                                  // only its own requests fail; the create and the others go on
        const int i = turn(p, w->proc++);
        APProcedure *q = &p->ports.proc[i];
        if (!w->fail_valid) { w->fail_valid = 1; w->fail_result = result; snprintf(w->fail_text, sizeof w->fail_text, "%.170s", text); }
        snprintf(q->failed, sizeof q->failed, "%s", why);
        say(c, "id=%.16s: procedure %.80s: %.150s", rt->cache_id, q->name, why);
        prove_next(c, w);
        return;
    }
    if (result == kAWRefused) ac_remember(&p->network, &p->ports, text);
    else if (result != kAWUnfit) {
        double hold = 60;
        for (int i = 0; i < rt->proof.failures && i < 3; i++) hold *= 10;
        rt->proof.failures++; rt->proof.until = aw_now() + hold;
    }
    end_create(c, w, result == kAWNoMemory ? kAneNoMemory : kAneUnsupported, why);
}

static void create(AHCore *c, const AHRequest *r)
{
    uint8_t *args = NULL;
    char cache_id[130] = "", reason[200] = "", identity[kAneCreateArgsIdentityText + 1] = "", file[kAneCreateArgsText] = "";
    uint32_t status = kAneUnsupported;
    int ri = -1, pid = 0;
    Program *p = NULL;
    Work *w = NULL;
    if (r->struct_in < kAneDirBytes) { snprintf(reason, sizeof reason, "create without a directory"); goto done; }
    const uint64_t args_addr = rd64(r->inl + kAneDirArgsAddr), args_len = rd64(r->inl + kAneDirArgsLen);
    const uint64_t out_addr = rd64(r->inl + kAneDirOutAddr), out_len = rd64(r->inl + kAneDirOutLen);
    if (args_len < 0x10 || args_len > (1u << 16) || out_len < kAneCreateOutBytes) { snprintf(reason, sizeof reason, "create directory sizes %llu / %llu", (unsigned long long)args_len, (unsigned long long)out_len); goto done; }
    args = malloc((size_t)args_len);
    if (!args || c->t.copy_in(c->t.ctx, r->request_id, args_addr, args, (uint32_t)args_len)) { snprintf(reason, sizeof reason, "cannot read the create arguments"); goto done; }
    trace_blob(c, r, "args", args, (size_t)args_len);
    if (!as_find_cache_id(args, (size_t)args_len, cache_id)) { snprintf(reason, sizeof reason, "no cache identifier in the create arguments"); goto done; }
    if (args_len >= kAneCreateArgsClientPid + 4) {
        memcpy(identity, args + kAneCreateArgsIdentity, kAneCreateArgsIdentityText);      // the last byte stays 0
        pid = (int)rd32(args + kAneCreateArgsClientPid);
    }
    // The compiled file the daemon loads: a NUL-terminated text inside its field.
    if (args_len >= kAneCreateArgsModelPath + kAneCreateArgsText && memchr(args + kAneCreateArgsModelPath, 0, kAneCreateArgsText))
        memcpy(file, args + kAneCreateArgsModelPath, sizeof file);
    ri = route_for(c, cache_id);
    Route *rt = &c->route[ri];
    rt->creates++;
    if (rt->proof.until > aw_now()) { snprintf(reason, sizeof reason, "%.150s (tried again in %.0f s)", rt->reason, rt->proof.until - aw_now()); goto done; }
    if (!(p = new_program(c))) { snprintf(reason, sizeof reason, "program table full"); status = kAneNoMemory; goto done; }
    p->route = ri;
    Reading *read = calloc(1, sizeof *read);
    if (!read || !(w = new_work(c, r, kCreate, p))) { free(read); snprintf(reason, sizeof reason, "out of memory"); status = kAneNoMemory; goto done; }
    w->out_addr = out_addr;
    read->job = (ARJob){.key = read->cache_id, .work = read_program, .drop = drop_reading};
    read->w = w; read->store = c->store;
    memcpy(read->identity, identity, sizeof identity); memcpy(read->cache_id, cache_id, sizeof cache_id); memcpy(read->program_file, file, sizeof file);
    read->client = (ASClient){pid, read->identity, as_rights_of(pid), read->program_file};
    read->client.rights.opened = &read->opened;
    read->want_graph = aw_outlook(c->worker[kSession]) != -2;
    read->first = rt->recent[0] - 1;
    free(args);
    ar_add(c->reader, &read->job);
    return;
done:
    free(args);
    if (p) free_program(p);
    if (ri >= 0 && !(c->route[ri].proof.until > aw_now())) snprintf(c->route[ri].reason, sizeof c->route[ri].reason, "%s", reason);
    say(c, "create pid=%d process=%s id=%.16s status=0x%x handle=0x0 %s", r->pid, r->process, cache_id, status, reason);
    complete(c, r, status, NULL, 0);
}

// The files of a create have been read: the program takes over what was found.
static void have_read(AHCore *c, Reading *r)
{
    Work *w = r->w;
    Program *p = w->p;
    Route *rt = &c->route[p->route];
    char reason[200];
    p->ports = r->ports; p->network = r->network;
    memcpy(p->entry, r->cache_id, sizeof p->entry);
    rt->origin = r->compiled ? kFromCompiled : r->ports.is_mil ? kFromMil : kFromGraph;
    if (r->compiled) {
        const char *name = strrchr(r->program_file, '/');
        snprintf(rt->compiled, sizeof rt->compiled, "%s", name ? name + 1 : r->program_file);
    }
    memcpy(rt->source, r->source, sizeof rt->source); memcpy(rt->because, r->because, sizeof rt->because); memcpy(reason, r->reason, sizeof reason);
    if (r->graph) say(c, "graph cache id=%.16s proc=%d %s", rt->cache_id, r->folder[0] ? r->first : 0, ag_from_cache(r->graph) ? "hit" : "miss");
    // One line per create whose model files were opened: the identity the kernel reported for those opens, not the one asked
    // for. Another one than the client's is a refusal, whatever else was found.
    const ASOpened *o = &r->opened;
    const unsigned me = (unsigned)geteuid(), uid = r->client.rights.uid, gid = r->client.rights.gid;
    if (o->wrong) {
        snprintf(reason, sizeof reason, "%sthe thread's identity was uid=%u gid=%u, not the client's uid=%u gid=%u", kModelOpens, o->uid, o->gid, uid, gid);
        say(c, "model opens: helper uid=%u, the thread's identity was uid=%u gid=%u, not the client's uid=%u gid=%u: the create is refused", me, o->uid, o->gid, uid, gid);
    } else if (o->switched) say(c, "model opens: helper uid=%u, files opened as uid=%u gid=%u (the client's)", me, o->uid, o->gid);
    else if (o->opens && me) say(c, "model opens: helper uid=%u, files opened with its own identity", me);
    else if (o->opens && uid == 0) say(c, "model opens: helper uid=0, the client is root too: files opened with its own identity");
    else if (o->opens) say(c, "model opens: helper uid=%u, no file opened as the client: the identity switch failed", me);
    const int failed = r->failed || o->wrong || add_procedures(c, p, reason, sizeof reason);
    if (!failed && r->folder[0]) {
        p->folder = strdup(r->folder);
        p->rights = r->client.rights; p->rights.opened = NULL;
        if (r->first >= 0 && r->first < p->ports.n_proc) { p->proc[r->first].asked = 1; memcpy(p->proc[r->first].because, r->because, sizeof r->because); }
    }
    if (!failed && r->graph) { p->proc[p->folder ? r->first : 0].graph = r->graph; r->graph = NULL; }
    ag_free(r->graph);
    free(r);
    if (failed) { end_create(c, w, kAneUnsupported, reason); return; }
    if (p->network.proven) w->proc = p->ports.n_proc;       // nothing to find out: answered at once
    prove_next(c, w);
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

// Populate: fill the client's description buffer for a program made by create (layout in aneabi.h). The symbols of all
// procedures one after another, each procedure's in the order of their names; descriptors stay zero (the daemon reads two
// alignment flags in them, both 0).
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
    const size_t need = (size_t)(p->n_in + p->n_out) * kAneTensorBytes + (size_t)p->ports.n_proc * kAneProcBytes;
    if (!addr || cap < need) { why = "description buffer absent or short"; goto done; }
    buf = calloc(1, need);
    if (!buf) { status = kAneNoMemory; why = "out of memory"; goto done; }
    for (int k = 0; k < p->ports.n_proc; k++) {
        const APProcedure *q = &p->ports.proc[k];
        uint8_t *proc = buf + (size_t)(p->n_in + p->n_out) * kAneTensorBytes + (size_t)k * kAneProcBytes;
        snprintf((char *)proc, kAneNameBytes, "%s", q->name);
        wr32(proc + kAneProcId, (uint32_t)k);
        wr32(proc + kAneProcInputCount, (uint32_t)q->n_in);
        wr32(proc + kAneProcOutputCount, (uint32_t)q->n_out);
        for (int i = 0; i < q->n_in + q->n_out; i++) {
            const int side = i >= q->n_in, n = side ? p->n_out : p->n_in, own = side ? i - q->n_in : i, at = own + (side ? p->proc[k].first_out : p->proc[k].first_in);
            uint8_t *base = buf + (side ? (size_t)p->n_in * kAneTensorBytes : 0);
            const uint64_t bytes = ap_surface(&q->port[i]);                                     // the whole surface the strides describe
            wr32(base + 4 * (size_t)at, bytes <= UINT32_MAX ? (uint32_t)bytes : UINT32_MAX);
            snprintf((char *)base + (size_t)n * kAneTensorNames + (size_t)at * kAneNameBytes, kAneNameBytes, "%s", q->port[i].name);
            wr32(proc + (side ? kAneProcOutputs : kAneProcInputs) + 4 * (size_t)own, (uint32_t)at);
        }
    }
    trace_blob(c, r, "out", buf, need);
    if (copy_out(c, r, addr, buf, need)) { status = kAneInternal; why = "cannot write the description buffer"; goto done; }
    status = kAneOK;
done:
    free(buf);
    say(c, "populate pid=%d process=%s status=0x%x handle=0x%llx %s", r->pid, r->process, status, p ? (unsigned long long)p->handle : 0ull, why);
    complete(c, r, status, NULL, 0);
}

// ---- requests

// The words of a request's completion message (FrameDone's): the state word says done only for a success, so the client
// library never takes a failure for one.
static void words(const AHRequest *r, uint32_t status, uint64_t args[kAneAsyncArgs])
{
    const int named = r->struct_in >= kAneReqTransaction + 8 && r->struct_in >= kAneReqHandle + 8;
    const uint64_t txn = named ? rd64(r->inl + kAneReqTransaction) : 0, handle = named ? rd64(r->inl + kAneReqHandle) : 0;
    memset(args, 0, kAneAsyncArgs * sizeof *args);
    args[kAneAsyncEvent] = 0;
    args[kAneAsyncTransactionLow] = txn & 0xffffffffu; args[kAneAsyncTransactionHigh] = txn >> 32;
    args[kAneAsyncHandleHigh] = handle >> 32; args[kAneAsyncHandleLow] = handle & 0xffffffffu;
    args[kAneAsyncState] = status == kAneOK ? kAneReqStateDone : 0; args[kAneAsyncFlags] = 1; args[11] = 5; args[12] = 5;
}

// The completion message of a request its caller does not wait for.
static void message(AHCore *c, const AHRequest *r, uint32_t status, uint64_t callback, uint64_t refcon)
{
    uint64_t args[kAneAsyncArgs];
    words(r, status, args);
    trace_blob(c, r, "async", args, sizeof args);
    if (c->t.complete_async(c->t.ctx, r->request_id, status, callback, refcon, args, kAneAsyncArgs)) say(c, "request pid=%d process=%s: completion message not sent", r->pid, r->process);
}

// A call the kext answered is announced before it can be delivered or lost: its failure message (kAneInternal, state not
// done) becomes the kext's abort completion for it now, so that every end the helper does not report itself (its exit or
// death, an error Complete, a deadline) still reaches the client by exactly one message. No work is made; the call comes
// later and is reported as any other (request()). Without a target from the client's open nothing can be set.
void ah_announced(AHCore *c, const AHRequest *r)
{
    uint64_t callback = 0, refcon = 0, args[kAneAsyncArgs];
    target(c, r, &callback, &refcon);
    if (!callback || !c->t.set_abort) { say(c, "announce pid=%d process=%s: no completion target from its open, no failure message set", r->pid, r->process); return; }
    words(r, kAneInternal, args);
    if (c->t.set_abort(c->t.ctx, r->request_id, kAneInternal, callback, refcon, args, kAneAsyncArgs)) say(c, "announce pid=%d process=%s: failure message not set", r->pid, r->process);
}

static uint8_t *surface(const Work *w, int k) { return (uint8_t *)w->map[k].base + w->map[k].base_offset; }
static const APPort *tensor(const Work *w, int k) { return &w->p->ports.proc[w->proc].port[w->port[k]]; }

// The answer to a request, once. why empty = done.
static void end_request(AHCore *c, Work *w, uint32_t status, int place, const char *why)
{
    Program *p = w->p;
    const AHRequest *r = &w->r;
    Route *rt = &c->route[p->route];
    c->tracing = w->traced;
    for (int i = 0; w->open && i < w->n_in + w->n_out; i++) c->t.unmap(c->t.ctx, w->map[i].token);
    rt->requests++; rt->last_ms = (aw_now() - w->since) * 1e3;
    if (status != kAneOK) { rt->failed_requests++; say(c, "request pid=%d process=%s handle=0x%llx status=0x%x %s", r->pid, r->process, (unsigned long long)rd64(r->inl + kAneReqHandle), status, why); }
    else {
        // Where it ran: into the program's route, and into the log for a program's first requests and every change.
        rt->dsp = aw_info(p->proc[w->proc].dsp);
        rt->dsp.because = NULL;                               // it belongs to the session
        if (place == kDSP) rt->because[0] = 0; else if (w->because[0]) snprintf(rt->because, sizeof rt->because, "%s", w->because);
        rt->place = place; rt->ran[place]++; rt->seconds[place] += w->call.seconds;
        if (p->served++ < 4 || p->place != place)
            say(c, "request pid=%d process=%s handle=0x%llx id=%.16s ran=%s procedure=%d name=%.100s compute_ms=%.2f total_ms=%.2f%s%s", r->pid, r->process, (unsigned long long)p->handle,
                rt->cache_id, place == kDSP ? "dsp" : "cpu", w->proc, p->ports.proc[w->proc].name, w->call.seconds * 1e3, rt->last_ms,
                place == kCPU && rt->because[0] ? " because=" : "", place == kCPU ? rt->because : "");
        p->place = place;
    }
    const uint64_t txn = rd64(r->inl + kAneReqTransaction), handle = rd64(r->inl + kAneReqHandle);
    if (!w->open) {}
    else if (w->no_wait && (status == kAneOK || r->answered)) message(c, r, status, w->callback, w->refcon);
    else if (status == kAneOK) {
        // The reply as the reference driver fills it (transaction and handle echoed, the flags word and the two
        // trailing bytes as a Mac sent them), with the state word this OS version's library accepts.
        uint8_t reply[kAneReqReplyBytes] = {0};
        wr64(reply + kAneReqReplyTransaction, txn);
        wr64(reply + kAneReqReplyHandle, handle);
        wr32(reply + kAneReqReplyFlags, 1); wr32(reply + kAneReqReplyState, kAneReqStateDone); reply[0x39] = 5; reply[0x3a] = 5;
        trace_blob(c, r, "reply", reply, sizeof reply);
        complete(c, r, kAneOK, reply, sizeof reply);
    } else complete(c, r, status, NULL, 0);
    c->tracing = 0;
    free_work(w);
}

// The inputs, as each child wants them. Read from the surfaces at every attempt, never from a failed child's memory.
static void fill_dsp(AWCall *call, void *in)
{
    const Work *w = (Work *)call;
    const Procedure *q = &w->p->proc[w->proc];
    for (int k = 0; w->open && k < w->n_in; k++) ap_load(tensor(w, k), surface(w, k), (float *)(void *)((char *)in + ag_flat_port(q->graph, 0, q->graph_in[w->port[k]])));
}
static void fill_cpu(AWCall *call, void *in)
{
    const Work *w = (Work *)call;
    for (int k = 0; w->open && k < w->n_in; k++) ap_load_net(tensor(w, k), surface(w, k), (float *)in + ac_input_at(&w->p->ports.proc[w->proc], w->port[k]));
}

static const float *output_of(const Work *w, int port, int place)
{
    const APProcedure *q = &w->p->ports.proc[w->proc];
    const Procedure *d = &w->p->proc[w->proc];
    if (place == kDSP) return (const float *)(const void *)((const char *)aw_output(d->dsp) + ag_flat_port(d->graph, 1, d->graph_out[port - q->n_in]));
    return (const float *)aw_output(w->call.program) + ac_output_at(q, port - q->n_in);
}

static void next_stage(AHCore *c, Work *w);
enum { kTryDSP, kTryCPU, kTryAlone, kNoMore };

#ifdef PIANO_ANE_SELFCHECK
// Test build only: a program's first DSP run next to the system runtime on the same inputs. 1: the request goes on there.
// Differences that are zero in half precision count as none: a cosine says nothing about an output of 1e-31.
static int self_check(AHCore *c, Work *w, int place)
{
    Program *p = w->p;
    const APProcedure *q = &p->ports.proc[w->proc];
    const Procedure *d = &p->proc[w->proc];
    if (place == kDSP) {
        if (p->place == kDSP || w->kept) return 0;
        const size_t bytes = ag_flat_port(d->graph, 1, ag_output_count(d->graph));
        if (!(w->kept = malloc(bytes))) return 0;
        memcpy(w->kept, aw_output(d->dsp), bytes);
        w->kept_s = w->call.seconds;
        w->stage = kTryCPU;
        next_stage(c, w);
        return 1;
    }
    for (int i = 0; w->kept && i < q->n_out; i++) {
        const APPort *t = &q->port[q->n_in + i];
        const AGDistance f = ag_distance(output_of(w, q->n_in + i, kCPU), w->kept + ag_flat_port(d->graph, 1, d->graph_out[i]) / sizeof(float), ap_count(t));
        say(c, "selfcheck %s handle=0x%llx id=%.16s output=%s max=%.4g max_diff=%.4g cosine=%.6f", f.cosine >= kAGCosine || f.diff < 0x1p-25f ? "PASS" : "FAIL",
            (unsigned long long)p->handle, c->route[p->route].cache_id, t->name, f.top, f.diff, f.cosine);
    }
    return 0;
}
#endif

// A run's steady time (not a build's) on the side that computed it. The CPU's is the first-load run of a configuration
// (while its graph is read and built); the DSP's is its first run after the background build. When both are measured and
// the CPU is faster by more than 10 ms and by at least a quarter (cpu <= 3/4 of dsp), later requests of this procedure go
// to the CPU child; one line in the log gives both times. Until then, and whenever the DSP is faster or tied, it stays the
// default.
static void measured(AHCore *c, Work *w, double seconds)
{
    Program *p = w->p;
    Procedure *q = &p->proc[w->proc];
    if (q->prefer_cpu || !(seconds > 0)) return;
    const double ms = seconds * 1e3;
    if (w->stage == kTryDSP) q->dsp_ms = ms;
    else if (w->stage == kTryCPU && w->first_cpu) q->cpu_ms = ms;
    else return;
    if (q->cpu_ms > 0 && q->dsp_ms > q->cpu_ms + 10 && q->cpu_ms * 4 <= q->dsp_ms * 3) {
        q->prefer_cpu = 1;
        say(c, "route id=%.16s procedure=%d name=%.100s to=cpu cpu_ms=%.2f dsp_ms=%.2f", c->route[p->route].cache_id, w->proc, p->ports.proc[w->proc].name, q->cpu_ms, q->dsp_ms);
    }
}

static void ran(AWCall *call, int result, const char *text)
{
    Work *w = (Work *)call;
    AHCore *c = w->c;
    Route *rt = &c->route[w->p->route];
    int place = w->stage == kTryDSP ? kDSP : kCPU;
    if (result == kAWGood) {
        measured(c, w, w->call.seconds);
        if (!w->open) { end_request(c, w, kAneOK, place, ""); return; }
#ifdef PIANO_ANE_SELFCHECK
        if (self_check(c, w, place)) return;
        if (w->kept) { place = kDSP; w->call.seconds = w->kept_s; }          // the answer is the DSP's
#endif
        for (int k = w->n_in; k < w->n_in + w->n_out; k++) if (tensor(w, k)->elem_bytes == 1 && !ap_numbers(tensor(w, k), output_of(w, w->port[k], place))) {
            char why[200];
            snprintf(why, sizeof why, "not computed: %.80s has values that are no numbers", tensor(w, k)->name);
            end_request(c, w, kAneInternal, kNowhere, why);
            return;
        }
        // Every output is computed, named by the request or not, so that one run serves any subset.
        for (int k = w->n_in; k < w->n_in + w->n_out; k++) {
            const float *from = output_of(w, w->port[k], place);
#ifdef PIANO_ANE_SELFCHECK
            if (w->kept) from = w->kept + ag_flat_port(w->p->proc[w->proc].graph, 1, w->p->proc[w->proc].graph_out[w->port[k] - w->p->ports.proc[w->proc].n_in]) / sizeof(float);
#endif
            ap_store(tensor(w, k), from, surface(w, k));
        }
        end_request(c, w, kAneOK, place, "");
        return;
    }
    snprintf(w->because, sizeof w->because, "%s", text);
    if (w->stage == kTryDSP) rt->fallbacks += result == kAWFailed || result == kAWLost;       // else it was not translated
    else if (w->stage == kTryCPU) { rt->repeats++; say(c, "request pid=%d id=%.16s: run again alone: %s", w->r.pid, rt->cache_id, text); }
    w->stage++;
    next_stage(c, w);
}

// Hands a request to the next place that can compute it.
static void next_stage(AHCore *c, Work *w)
{
    Program *p = w->p;
    const APProcedure *a = &p->ports.proc[w->proc];
    if (w->kind == kRequest && a->failed[0]) {                  // its proof did not build it: this request only
        char why[200];
        snprintf(why, sizeof why, "procedure %.60s: %.130s", a->name, a->failed);
        end_request(c, w, kAneInternal, kNowhere, why);
        return;
    }
    Procedure *q = &p->proc[w->proc];
    const double seconds = p->ports.proc[w->proc].seconds, limit = c->cpu_limit + 20 * seconds;
    if (!w->open) w->stage = kNoMore;                          // nobody waits for it
    if (w->stage == kTryDSP && p->folder && !q->dsp) {         // its first request runs on the CPU, the next ones find the graph
        translate(c, p, w->proc);
        w->first_cpu = 1;
        snprintf(w->because, sizeof w->because, "%s", q->because[0] ? q->because : q->asked ? "its configuration is being translated" : "not translated: too many configurations in use");
    }
    for (; w->stage < kNoMore; w->stage++) {
        AWProgram *to = w->stage == kTryDSP ? q->dsp : w->stage == kTryCPU ? q->cpu : q->alone;
        w->call = (AWCall){.fill = w->stage == kTryDSP ? fill_dsp : fill_cpu, .done = ran, .limit_s = w->stage == kTryDSP ? c->dsp_limit : limit < kLongestRun ? limit : kLongestRun};
        if (to && !aw_call(to, &w->call)) return;
        if (w->stage == kTryDSP && q->dsp) snprintf(w->because, sizeof w->because, "%s", aw_info(q->dsp).because);
    }
    char why[200];
    snprintf(why, sizeof why, "not computed: %.180s", w->because);
    if (w->open) {
        // Nothing here computes it any more: later loads are refused, so that a client that can will use another way.
        Route *rt = &c->route[p->route];
        rt->proof.failures++; rt->proof.until = aw_now() + 600;
        snprintf(rt->reason, sizeof rt->reason, "%s", why);
    }
    end_request(c, w, kAneInternal, kNowhere, why);
}

static void request(AHCore *c, const AHRequest *r)
{
    uint32_t status = kAneBadArgument;
    char why[200] = "";
    uint8_t named[kAPMaxPorts] = {0};
    Program *p = NULL;
    Work *w = NULL;
    int mapped = 0;
    if (r->struct_in < kAneReqBytes || r->struct_out < kAneReqReplyBytes) { snprintf(why, sizeof why, "request sizes %u / %u", r->struct_in, r->struct_out); goto refused; }
    p = find_program(c, rd64(r->inl + kAneReqHandle));
    if (!p) { snprintf(why, sizeof why, "unknown program handle"); goto refused; }
    // Its shared events (the list at kAneReqEvents) are the kext's: it held the request until its waits were reached and
    // signals its events itself; the helper never reads the list.
    const uint32_t proc = rd32(r->inl + kAneReqProcedure), nin = rd32(r->inl + kAneReqInputCount), nout = rd32(r->inl + kAneReqOutputCount);
    if (proc >= (uint32_t)p->ports.n_proc) { snprintf(why, sizeof why, "procedure %u of %d", proc, p->ports.n_proc); goto refused; }
    const APProcedure *q = &p->ports.proc[proc];
    if (nin != (uint32_t)q->n_in || nout < 1 || nout > (uint32_t)q->n_out) { snprintf(why, sizeof why, "request has %u inputs, %u outputs; program %d, %d", nin, nout, q->n_in, q->n_out); goto refused; }
    if (!(w = new_work(c, r, kRequest, p))) { status = kAneNoMemory; goto refused; }
    w->proc = (int)proc; w->n_in = (int)nin; w->n_out = (int)nout;
    // Scalar 0 says whether the caller waits in the call (1) or wants a completion message (0; the kext answers only such
    // calls itself).
    w->no_wait = r->scalar_in_count >= 1 && !r->scalar_in[0];
    target(c, r, &w->callback, &w->refcon);
    if (w->no_wait && (!w->callback || !c->t.complete_async)) { status = kAneUnsupported; snprintf(why, sizeof why, "request without wait, and no completion target from its open"); goto refused; }
    if (!(w->map = calloc(nin + nout, sizeof *w->map)) || !(w->port = calloc(nin + nout, sizeof *w->port))) { status = kAneNoMemory; goto refused; }
    // Map every surface and check that the tensor fits before touching it.
    for (uint32_t k = 0; k < nin + nout; k++) {
        const int is_out = k >= nin;
        const uint32_t id = rd32(r->inl + kAneReqSurfaceIds + 4 * k), sym = rd32(r->inl + kAneReqSymbolIndices + 4 * k);
        const uint32_t first = (uint32_t)(is_out ? p->proc[proc].first_out : p->proc[proc].first_in);
        if (sym < first || sym - first >= (uint32_t)(is_out ? q->n_out : q->n_in)) { snprintf(why, sizeof why, "symbol index %u", sym); goto refused; }
        w->port[k] = (int)(sym - first) + (is_out ? q->n_in : 0);
        if (named[w->port[k]]++) { snprintf(why, sizeof why, "symbol %u named twice", sym); goto refused; }
        const APPort *t = &q->port[w->port[k]];
        if (c->t.map_surface(c->t.ctx, r->request_id, id, is_out, &w->map[k])) { snprintf(why, sizeof why, "surface for %.100s not mapped", t->name); goto refused; }
        mapped++;
        const AHSurface *s = &w->map[k];
        const uint64_t span = ap_span(t), room = s->base_offset > s->length ? 0 : s->length - s->base_offset;
        if (!span || span > room) { snprintf(why, sizeof why, "surface for %.100s holds %llu bytes, tensor needs %llu", t->name, (unsigned long long)room, (unsigned long long)span); goto refused; }
    }
    p->proc[proc].used = ++p->uses;
    if (p->folder) remember(&c->route[p->route], (int)proc);
    w->stage = p->proc[proc].prefer_cpu ? kTryCPU : kTryDSP;      // the DSP unless the hands-on measurement chose the CPU
    next_stage(c, w);
    return;
refused:
    for (int i = 0; i < mapped; i++) c->t.unmap(c->t.ctx, w->map[i].token);
    if (p) { c->route[p->route].requests++; c->route[p->route].failed_requests++; }
    if (w) free_work(w);
    say(c, "request pid=%d process=%s status=0x%x %s", r->pid, r->process, status, why);
    // A call the kext answered hears it by the message, with this status (an error Complete would end it with the
    // failure message set at its announcement instead).
    uint64_t callback = 0, refcon = 0;
    if (r->answered) target(c, r, &callback, &refcon);
    if (r->answered && callback && c->t.complete_async) message(c, r, status, callback, refcon);
    else complete(c, r, status, NULL, 0);
}

// After prepare the caller has its answer: the time until its first request goes into the place that will compute it.
static void warm(AWCall *call, int result, const char *text)
{
    Work *w = (Work *)call;
    (void)result; (void)text;
    w->p->proc[w->proc].warming = 0;
    free_work(w);
}
static void warm_one(AHCore *c, Program *p, int k, AWProgram *to)
{
    Work *w = to && !p->proc[k].warming ? new_work(c, NULL, kWarm, p) : NULL;
    if (!w) return;
    w->proc = k;
    p->proc[k].warming = 1;
    w->call = (AWCall){.done = warm};
    if (aw_call(to, &w->call)) warm(&w->call, kAWLost, "");
}
static void warm_up(AHCore *c, Program *p)
{
    if (p->ports.n_proc == 1) { warm_one(c, p, 0, aw_usable(p->proc[0].dsp) ? p->proc[0].dsp : p->proc[0].cpu); return; }
    // Of several configurations: those that are asked for again and again.
    for (int k = 0; k < p->ports.n_proc; k++) if (aw_usable(p->proc[k].dsp)) warm_one(c, p, k, p->proc[k].dsp);
}

// ---- the calls

// The caller of a pending call is gone (its call was ended by the transport). Nothing of it may be touched any more; what
// a child is computing for it is dropped when it arrives.
void ah_cancelled(AHCore *c, uint64_t request_id)
{
    for (Work *w = c->work; w; w = w->next) if (w->open && w->r.request_id == request_id && w->kind != kWarm) {
        for (int i = 0; w->kind == kRequest && i < w->n_in + w->n_out; i++) c->t.unmap(c->t.ctx, w->map[i].token);
        w->open = 0;
        say(c, "request pid=%d process=%s: its caller stopped waiting after %.1f s", w->r.pid, w->r.process, aw_now() - w->since);
        if (w->kind == kRequest && aw_cancel(&w->call)) free_work(w);          // a create's proof is wanted all the same
        break;
    }
    c->t.complete(c->t.ctx, request_id, kAneUnsupported, NULL, 0);        // the transport frees its entry with this
}

int ah_pending(const AHCore *c) { int n = 0; for (const Work *w = c->work; w; w = w->next) n += w->open; return n; }

int ah_poll(AHCore *c)
{
    enum { kEvery = 3, kMore = 30 };                          // seconds: a caller's deadline is moved on while its work is in hand
    int moved = 0;
    for (ARJob *job; (job = ar_take(c->reader)); moved = 1) {
        if (job->work == read_program) have_read(c, (Reading *)job); else if (job->work == read_one) have_translated(c, (Translating *)job); else { free(job); c->cleaning = 0; clean_store(c); }
    }
    for (int i = 0; i < kWorkers; i++) moved |= aw_poll(c->worker[i]);
    const double now = aw_now();
    for (Work *w = c->work; w; w = w->next) if (w->open && c->t.extend && now - w->extended >= kEvery) { w->extended = now; c->t.extend(c->t.ctx, w->r.request_id, kMore * 1000); }
    return moved;
}

double ah_wake(const AHCore *c)
{
    double t = ar_wake(c->reader);
    if (ah_pending(c) && t > 1) t = 1;
    for (int i = 0; i < kWorkers; i++) { const double w = aw_wake(c->worker[i]); if (w < t) t = w; }
    return t;
}

int ah_fds(const AHCore *c, int fds[kAHMaxFds])
{
    int n = 0;
    fds[n++] = ar_fd(c->reader);
    for (int i = 0; i < kWorkers; i++) if (aw_fd(c->worker[i]) >= 0) fds[n++] = aw_fd(c->worker[i]);
    return n;
}

void ah_destroy(AHCore *c)
{
    if (!c) return;
    for (Work *w = c->work; w; w = w->next) if (w->open) complete(c, &w->r, kAneInternal, NULL, 0);
    const double end = aw_awake() + 3;                        // one limit for everything: launchd kills after 5 s (ExitTimeOut)
    ar_destroy(c->reader, end);
    for (int i = 0; i < kMaxPrograms; i++) if (c->prog[i].used) free_program(&c->prog[i]);
    aw_destroy(c->worker, kWorkers, end);
    for (Work *w; (w = c->work);) {                           // last: their calls are in the workers' lists until then
        c->work = w->next;
        free(w->map); free(w->port); free(w->kept); free(w);
    }
    free(c);
}

static void handle(AHCore *c, const AHRequest *r);

void ah_handle(AHCore *c, const AHRequest *r)
{
    c->tracing = 0;
    if (c->trace_left > 0) {
        c->trace_left--; c->tracing = (int)++c->trace_seq;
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
            complete(c, r, kAneBadArgument, NULL, 0);
            return;
        }
        if (r->path == kAnePathDirect) remember_client(c, r);
        open_reply(r, out);
        trace_blob(c, r, "reply", out, sizeof out);
        complete(c, r, kAneOK, out, sizeof out);
        return;
    }
    if (r->selector == 1 && !r->struct_out) { complete(c, r, kAneOK, NULL, 0); return; }   // close
    if (r->path == kAnePathRegular && r->selector == kAneRegPopulate) { populate(c, r); return; }
    if (r->path == kAnePathRegular && (r->selector == kAneRegPrepare || r->selector == kAneRegUnprepare) && r->struct_in == kAnePrepareBytes &&
        (r->struct_out == kAnePrepareBytes || !r->struct_out)) {
        // Nothing the caller has to wait for: the program is ready after create. The reply echoes the caller's bytes and
        // names no intermediate buffer (0).
        uint8_t reply[kAnePrepareBytes];
        Program *p = find_program(c, rd64(r->inl + kAnePrepareHandle));
        memcpy(reply, r->inl, sizeof reply);
        wr64(reply + kAnePrepareReplyBuffer, 0);
        say(c, "%s pid=%d process=%s handle=0x%llx %s", r->selector == kAneRegPrepare ? "prepare" : "unprepare", r->pid, r->process,
            (unsigned long long)rd64(r->inl + kAnePrepareHandle), p ? "" : "unknown program handle");
        if (p && r->struct_out) trace_blob(c, r, "reply", reply, sizeof reply);
        complete(c, r, p ? kAneOK : kAneBadArgument, p && r->struct_out ? reply : NULL, p && r->struct_out ? sizeof reply : 0);
        if (p && r->selector == kAneRegPrepare) warm_up(c, p);
        return;
    }
    if (r->path == kAnePathRegular && r->selector == kAneRegStatus && r->struct_out == kAneStatusBytes) {
        uint8_t status[kAneStatusBytes] = {0};       // the one field the client reads (u32 at 0x10, a device subtype) stays 0
        complete(c, r, kAneOK, status, sizeof status);
        return;
    }
    if (r->path == kAnePathDirect && r->struct_in == kAneMapBytes && ((r->selector == kAneDirMap && r->struct_out == kAneMapBytes) || (r->selector == kAneDirUnmap && !r->struct_out))) {
        // Nothing to do ahead of a request: it names its surfaces itself. No addresses, and no scalar: no request kept ready.
        const int map = r->selector == kAneDirMap;
        const Program *p = find_program(c, rd64(r->inl + kAneMapHandle));
        const uint32_t n = rd32(r->inl + kAneMapCount);
        uint8_t reply[kAneMapBytes];
        memcpy(reply, r->inl, sizeof reply);
        for (uint32_t i = 0; i < kAneMapMaxSurfaces; i++) wr64(reply + i * kAneMapEntryBytes + kAneMapEntryAddress, 0);
        const uint32_t status = p && n <= kAneMapMaxSurfaces ? kAneOK : kAneBadArgument;
        say(c, "%s pid=%d process=%s handle=0x%llx surfaces=%u status=0x%x", map ? "map" : "unmap", r->pid, r->process, (unsigned long long)rd64(r->inl + kAneMapHandle), n, status);
        complete(c, r, status, map && !status ? reply : NULL, map && !status ? sizeof reply : 0);
        return;
    }
    if (r->path == kAnePathRegular && r->selector == kAneRegDestroy && r->struct_in >= 8) {
        Program *p = find_program(c, rd64(r->inl));
        if (p) drop_program(p);
        complete(c, r, p ? kAneOK : kAneBadArgument, NULL, 0);
        return;
    }
    // Everything else is not implemented yet: say so to the caller and leave a line that names the call.
    say(c, "unhandled path=%u selector=%u in=0x%x out=0x%x pid=%d process=%s", r->path, r->selector, r->struct_in, r->struct_out, r->pid, r->process);
    complete(c, r, kAneUnsupported, NULL, 0);
}
