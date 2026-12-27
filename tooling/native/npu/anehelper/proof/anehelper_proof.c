// SPDX-License-Identifier: BSD-2-Clause-Patent
// Proof boots only. The installed task builds anehelper_main.c separately.
// piano-aned-helper-proof: the one root helper behind the PianoAne kext. It attaches to the kext's control service, tells
// it which neural engine to present, and answers the calls the system's neural-engine clients make (anecore.c).
// The kext only forwards and bounds; everything about programs and tensors is decided here, so a fix is a new
// helper binary, not a new kernel.
//
// usage: piano-aned-helper-proof [--ane-type N] [--arch NAME] [--store DIR] [--daemon-root DIR]... [--routes FILE]
//                          [--ready-seconds N] [--attach-only] [--log FILE] [--trace DIR [--trace-calls N]]
#include <IOKit/IOKitLib.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "PianoAneControl.h"
#include "aneabi.h"
#include "anecore.h"

typedef struct {
    io_connect_t conn;
    uint64_t current;          // the request being handled
    int current_async;
    unsigned transport_errors;
    FILE *log;
} Link;

static volatile sig_atomic_t g_stop, g_dump;
static void on_stop(int s) { (void)s; g_stop = 1; }
static void on_dump(int s) { (void)s; g_dump = 1; }

// The reference driver answers a request in the call itself and sends no completion message (measured on a Mac), so
// reply is final: the kext releases the async reference it keeps for the call at once (kPianoAneAsyncFinal; a control
// header from before that value existed gets the shortest deadline instead).
#ifdef kPianoAneAsyncFinal
#define kAsyncReleaseMs kPianoAneAsyncFinal
#else
#define kAsyncReleaseMs 1u
#endif

static int op_complete(void *ctx, uint64_t request, uint32_t status, const void *out, uint32_t len)
{
    Link *l = ctx;
    const uint64_t in[5] = {request, status, 0, 0, l->current_async && request == l->current ? kAsyncReleaseMs : 0};
    const kern_return_t kr = IOConnectCallMethod(l->conn, kPianoAneSelComplete, in, 5, len ? out : NULL, len, NULL, NULL, NULL, NULL);
    if (kr) { l->transport_errors++; fprintf(l->log, "complete request=%llu rc=0x%x\n", (unsigned long long)request, kr); }
    return kr ? -1 : 0;
}

// A request its caller does not wait for: the call returns now (the kext keeps the caller's wake port as async
// pending), then the completion message goes to the function and refcon the caller's own open named (the kext checks
// that both values came from that client).
static int op_complete_async(void *ctx, uint64_t request, uint64_t callback, uint64_t refcon, const uint64_t *args, uint32_t nargs)
{
    Link *l = ctx;
    const uint64_t done[5] = {request, 0, 0, 0, 0};
    kern_return_t kr = IOConnectCallMethod(l->conn, kPianoAneSelComplete, done, 5, NULL, 0, NULL, NULL, NULL, NULL);
    if (!kr) {
        const uint64_t in[5] = {request, 0, 1, callback, refcon};
        kr = IOConnectCallMethod(l->conn, kPianoAneSelAsyncNotify, in, 5, args, nargs * sizeof *args, NULL, NULL, NULL, NULL);
    }
    if (kr) { l->transport_errors++; fprintf(l->log, "complete-async request=%llu rc=0x%x\n", (unsigned long long)request, kr); }
    return kr ? -1 : 0;
}

static int op_copy_in(void *ctx, uint64_t request, uint64_t address, void *buf, uint32_t len)
{
    Link *l = ctx;
    const uint64_t in[3] = {request, address, len};
    size_t got = len;
    const kern_return_t kr = IOConnectCallMethod(l->conn, kPianoAneSelCopyIn, in, 3, NULL, 0, NULL, NULL, buf, &got);
    if (kr || got != len) { fprintf(l->log, "copy-in request=%llu len=%u rc=0x%x got=%zu\n", (unsigned long long)request, len, kr, got); return -1; }
    return 0;
}

static int op_copy_out(void *ctx, uint64_t request, uint64_t address, const void *buf, uint32_t len)
{
    Link *l = ctx;
    const uint64_t in[2] = {request, address};
    const kern_return_t kr = IOConnectCallMethod(l->conn, kPianoAneSelCopyOut, in, 2, buf, len, NULL, NULL, NULL, NULL);
    if (kr) { fprintf(l->log, "copy-out request=%llu len=%u rc=0x%x\n", (unsigned long long)request, len, kr); return -1; }
    return 0;
}

static int op_map_surface(void *ctx, uint64_t request, uint32_t surface_id, int writable, AHSurface *out)
{
    Link *l = ctx;
    const uint64_t in[3] = {request, surface_id, writable ? kPianoAneSurfaceWritable : 0};
    uint64_t res[3] = {0};
    uint32_t nres = 3;
    PianoAneSurfaceInfo info;
    size_t info_len = sizeof info;
    const kern_return_t kr = IOConnectCallMethod(l->conn, kPianoAneSelMapSurface, in, 3, NULL, 0, res, &nres, &info, &info_len);
    if (kr || nres != 3 || info_len != sizeof info || !res[0]) {
        fprintf(l->log, "map-surface request=%llu rc=0x%x\n", (unsigned long long)request, kr);
        return -1;
    }
    *out = (AHSurface){(void *)(uintptr_t)res[0], res[1], res[2], info.baseOffset};
    return 0;
}

static int op_unmap(void *ctx, uint64_t token)
{
    Link *l = ctx;
    return IOConnectCallMethod(l->conn, kPianoAneSelUnmap, &token, 1, NULL, 0, NULL, NULL, NULL, NULL) ? -1 : 0;
}

static void write_routes(const AHCore *core, const char *path)
{
    char part[1100];
    if (!path || snprintf(part, sizeof part, "%s.new", path) >= (int)sizeof part) return;
    FILE *f = fopen(part, "w");
    if (!f) return;
    ah_write_routes(core, f);
    if (!fclose(f)) rename(part, path);
}

static double now_s(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (double)ts.tv_sec + ts.tv_nsec * 1e-9; }

int main(int argc, char **argv)
{
    // The engine class we present. h16: the class whose compiler input the executor is measured to run (four system
    // networks, tablet 12-22 12:41). Under h17s the same subject-lifting network arrives with a unit kind (NeuronCustom)
    // we hold no sample of yet (tablet 12-22 17:32), so h17s waits for that sample.
    uint64_t ane_type = 0xd0;
    const char *arch = "h16", *routes = NULL, *log_path = NULL;
    ASConfig store = {.store_root = "/private/var/piano/ane-store"};
    int ready_seconds = 0, attach_only = 0;
    const char *trace_dir = NULL;
    unsigned trace_calls = 400;
    for (int i = 1; i < argc; i++) {
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(argv[i], "--attach-only")) attach_only = 1;
        else if (!v) { fprintf(stderr, "piano-aned-helper: %s needs a value\n", argv[i]); return 2; }
        else if (!strcmp(argv[i], "--ane-type")) { ane_type = strtoull(v, NULL, 0); i++; }
        else if (!strcmp(argv[i], "--arch")) { arch = v; i++; }
        else if (!strcmp(argv[i], "--store")) { store.store_root = v; i++; }
        else if (!strcmp(argv[i], "--daemon-root")) { if (store.n_roots < kASMaxRoots) store.daemon_root[store.n_roots++] = v; i++; }
        else if (!strcmp(argv[i], "--routes")) { routes = v; i++; }
        else if (!strcmp(argv[i], "--ready-seconds")) { ready_seconds = atoi(v); i++; }
        else if (!strcmp(argv[i], "--log")) { log_path = v; i++; }
        else if (!strcmp(argv[i], "--trace")) { trace_dir = v; i++; }
        else if (!strcmp(argv[i], "--trace-calls")) { trace_calls = (unsigned)strtoul(v, NULL, 0); i++; }
        else { fprintf(stderr, "piano-aned-helper: unknown option %s\n", argv[i]); return 2; }
    }
    if (!store.n_roots) {
        store.daemon_root[0] = "/Library/Caches/com.apple.aned";
        store.daemon_root[1] = "/Library/Caches/com.apple.aneuserd";
        store.n_roots = 2;
    }
    if (!ane_type || ane_type > 0xffffffffu || strlen(arch) >= kPianoAneArchBytes) { fprintf(stderr, "piano-aned-helper: bad --ane-type / --arch\n"); return 2; }
    FILE *log = log_path ? fopen(log_path, "a") : stderr;
    if (!log) { fprintf(stderr, "piano-aned-helper: %s: %s\n", log_path, strerror(errno)); return 1; }
    setvbuf(log, NULL, _IOLBF, 0);

    const io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(kPianoAneControlClass));
    if (!service) { fprintf(log, "no %s service (kext not in this kernel collection)\n", kPianoAneControlClass); return 1; }
    Link link = {.log = log};
    kern_return_t kr = IOServiceOpen(service, mach_task_self(), 0, &link.conn);
    IOObjectRelease(service);
    if (kr) { fprintf(log, "open rc=0x%x (root only; one helper at a time)\n", kr); return 1; }
    uint64_t hello_in = kPianoAneControlVersion, hello[4] = {0};
    uint32_t n = 4;
    kr = IOConnectCallMethod(link.conn, kPianoAneSelHello, &hello_in, 1, NULL, 0, hello, &n, NULL, NULL);
    if (kr || n < 1 || hello[0] != kPianoAneControlVersion) { fprintf(log, "hello rc=0x%x kext-version=%llu helper-version=%u\n", kr, (unsigned long long)hello[0], kPianoAneControlVersion); return 1; }
    fprintf(log, "attached pid=%d version=%llu max-in-flight=%llu max-copy=%llu\n", (int)getpid(), (unsigned long long)hello[0], (unsigned long long)hello[1], (unsigned long long)hello[2]);

    const AHTransport transport = {&link, op_complete, op_copy_in, op_copy_out, op_map_surface, op_unmap, op_complete_async};
    AHCore *core = ah_create(&transport, &store, log);
    if (!core) return 1;
    if (trace_dir) ah_set_trace(core, trace_dir, trace_calls);
    struct sigaction sa = {0};
    sa.sa_handler = on_stop; sigaction(SIGTERM, &sa, NULL); sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = on_dump; sigaction(SIGUSR1, &sa, NULL);

    int ready = 0;
    if (!attach_only) {
        char arch_buf[kPianoAneArchBytes] = {0};
        snprintf(arch_buf, sizeof arch_buf, "%s", arch);
        const uint64_t in[2] = {1, ane_type};
        kr = IOConnectCallMethod(link.conn, kPianoAneSelSetReady, in, 2, arch_buf, sizeof arch_buf, NULL, NULL, NULL, NULL);
        fprintf(log, "ready ane-type=0x%llx arch=%s rc=0x%x\n", (unsigned long long)ane_type, arch, kr);
        if (kr) return 1;
        ready = 1;
    }
    const double start = now_s();
    double routes_written = 0;
    unsigned long handled = 0;
    uint8_t *buf = malloc(kPianoAneWaitBytes);
    while (buf && !g_stop) {
        if (ready && ready_seconds && now_s() - start >= ready_seconds) {
            const uint64_t in[2] = {0, 0};
            kr = IOConnectCallMethod(link.conn, kPianoAneSelSetReady, in, 2, NULL, 0, NULL, NULL, NULL, NULL);
            fprintf(log, "not-ready after %d s rc=0x%x handled=%lu\n", ready_seconds, kr, handled);
            ready = 0;
        }
        if (g_dump || (routes && handled && now_s() - routes_written >= 1)) {
            g_dump = 0;
            write_routes(core, routes);
            if (!routes) ah_write_routes(core, log);
            routes_written = now_s();
        }
        const uint64_t timeout_ms = 1000;
        size_t got = kPianoAneWaitBytes;
        kr = IOConnectCallMethod(link.conn, kPianoAneSelWaitRequest, &timeout_ms, 1, NULL, 0, NULL, NULL, buf, &got);
        if (kr == kIOReturnTimeout || kr == kIOReturnAborted) continue;
        if (kr) { fprintf(log, "wait rc=0x%x\n", kr); break; }
        PianoAneRequestHeader h;
        if (got < sizeof h) { fprintf(log, "wait returned %zu bytes\n", got); break; }
        memcpy(&h, buf, sizeof h);
        if (h.size != sizeof h || h.inlineBytes > got - sizeof h || h.inlineBytes > kPianoAneMaxInline) { fprintf(log, "wait header size=%u inline=%u got=%zu\n", h.size, h.inlineBytes, got); break; }
        if (h.kind == kPianoAneKindClientClosed) { ah_client_closed(core, h.clientId); continue; }
        link.current = h.requestId; link.current_async = 0;
        if (h.kind == kPianoAneKindCallCancelled) { op_complete(&link, h.requestId, kAneUnsupported, NULL, 0); continue; }
        if (h.kind != kPianoAneKindCall) { fprintf(log, "unknown request kind %u\n", h.kind); continue; }
        link.current_async = (h.flags & kPianoAneRequestAsync) != 0;
        AHRequest r = {.request_id = h.requestId, .client_id = h.clientId, .pid = h.pid, .path = h.path, .selector = h.selector,
                       .scalar_in_count = h.scalarInCount, .struct_in = h.inlineBytes, .struct_out = h.structOut, .inl = buf + sizeof h};
        memcpy(r.process, h.process, sizeof r.process);
        r.process[sizeof r.process - 1] = 0;
        memcpy(r.scalar_in, h.scalarIn, sizeof r.scalar_in);
        ah_handle(core, &r);
        handled++;
    }
    // Leaving: the kext withdraws the device when the control connection closes; say so first for a clean log.
    if (ready) {
        const uint64_t in[2] = {0, 0};
        IOConnectCallMethod(link.conn, kPianoAneSelSetReady, in, 2, NULL, 0, NULL, NULL, NULL, NULL);
    }
    write_routes(core, routes);
    fprintf(log, "exit handled=%lu transport-errors=%u\n", handled, link.transport_errors);
    ah_write_routes(core, log);
    ah_destroy(core);
    free(buf);
    IOServiceClose(link.conn);
    return 0;
}
