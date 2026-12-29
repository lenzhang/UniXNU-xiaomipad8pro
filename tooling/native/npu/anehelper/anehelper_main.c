// SPDX-License-Identifier: BSD-2-Clause-Patent
// piano-aned-helper: the one root helper behind the PianoAne kext. It attaches to the kext's control service, tells
// it which neural engine to present, and answers the calls the system's neural-engine clients make (anecore.c).
// The kext only forwards and bounds; everything about programs and tensors is decided here, so a fix is a new
// helper binary, not a new kernel.
//
// Programs are computed by child processes, looked up next to this binary: piano-ane-dsp (the DSP's matrix and vector units,
// through ../dsp-skel) and piano-ane-cpu (the system's own CPU runtime) for what the first does not cover (anecore.h). One
// thread takes the calls from the kext; everything else happens in the main loop, which never waits for a computation.
//
// The gate: the engine is offered (SetReady(1)) only after the FastRPC service is up and the DSP child has run its three proof
// programs with the CPU's results. Until then, and when any of it fails, the helper is attached and not ready: the kext then
// publishes nothing and forwards no call, so for every client this is a Mac without a neural engine. It rests so until it is
// told to stop; it never ends by itself over a DSP that is not there, so nothing restarts it.
//
// The installed program (unit piano-ane-helper of configs/userland.toml, a job of PianoHelper) takes no option but --version
// and writes to stderr, the job's log file. It ends with status 0 when this system has nothing for it (an older kext, no CPU
// child: not started again before the next boot or update) or it was told to stop, and with 1 when another try may help (no
// service yet, another helper attached, the connection lost), which PianoHelper makes a minute later at the earliest.
//
// usage: piano-aned-helper [--version]
// built with PIANO_ANE_TEST_OPTIONS, for a proof boot:
//        piano-aned-helper [--ane-type N] [--arch NAME] [--store DIR] [--daemon-root DIR]... [--routes FILE]
//                          [--ready-seconds N] [--attach-only] [--without-dsp] [--log FILE] [--trace DIR [--trace-calls N]]
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "PianoAneControl.h"
#include "aneabi.h"
#include "anecore.h"
#include "aneflavour.h"
#include "anegate.h"

// One definition of the control interface: PianoAneControl.h of package/PianoAne (build-anehelper.sh -I), never a copy
// here. This helper speaks version 2 (the kext serves the shared events, answers such calls and announces them); a header of another
// version does not build, and Hello refuses a kext of another version (the kext refuses this helper the same way).
#if kPianoAneControlVersion != 2
#error "piano-aned-helper speaks PianoAne control version 2"
#endif

typedef struct Record { struct Record *next; size_t bytes; uint8_t data[kPianoAneWaitBytes]; } Record;
typedef struct {
    io_connect_t conn;
    uint64_t async[kPianoAneMaxInFlight];      // the pending requests that carry a wake port (0: free)
    unsigned transport_errors;
    FILE *log;
    // From the thread that waits in the kext to the main loop.
    pthread_mutex_t lock;
    Record *first, **last;
    kern_return_t wait_error;                  // not 0: that thread has ended
    int wake[2];
} Link;

static volatile int g_stop, g_dump;
static int g_wake = -1;
static void nudge(int fd) { const int e = errno; (void)!write(fd, "", 1); errno = e; }     // the pipe does not block; a full one wakes as well
static void on_stop(int s) { (void)s; g_stop = 1; nudge(g_wake); }
static void on_dump(int s) { (void)s; g_dump = 1; nudge(g_wake); }

static void *take_calls(void *ctx)
{
    Link *l = ctx;
    kern_return_t kr = KERN_SUCCESS;
    while (!kr) {
        const uint64_t timeout_ms = kPianoAneMaxWaitMs;
        Record *r = calloc(1, sizeof *r);
        if (!r) { kr = kIOReturnNoMemory; break; }
        r->bytes = sizeof r->data;
        kr = IOConnectCallMethod(l->conn, kPianoAneSelWaitRequest, &timeout_ms, 1, NULL, 0, NULL, NULL, r->data, &r->bytes);
        if (kr) { free(r); if (kr == kIOReturnTimeout || kr == kIOReturnAborted) kr = g_stop ? kIOReturnAborted : KERN_SUCCESS; continue; }
        pthread_mutex_lock(&l->lock);
        *l->last = r; l->last = &r->next;
        pthread_mutex_unlock(&l->lock);
        nudge(l->wake[1]);
    }
    pthread_mutex_lock(&l->lock);
    l->wait_error = kr;
    pthread_mutex_unlock(&l->lock);
    nudge(l->wake[1]);
    return NULL;
}

static Record *next_record(Link *l, kern_return_t *error)
{
    pthread_mutex_lock(&l->lock);
    Record *r = l->first;
    if (r && !(l->first = r->next)) l->last = &l->first;
    *error = r ? KERN_SUCCESS : l->wait_error;
    pthread_mutex_unlock(&l->lock);
    return r;
}

// The reference driver answers a request in the call itself and sends no completion message (measured on a Mac), so
// reply is final: the kext releases the async reference it keeps for the call at once (kPianoAneAsyncFinal).
static int op_complete(void *ctx, uint64_t request, uint32_t status, const void *out, uint32_t len)
{
    Link *l = ctx;
    int async = 0;
    for (unsigned i = 0; i < kPianoAneMaxInFlight; i++) if (l->async[i] == request) { l->async[i] = 0; async = 1; }
    const uint64_t in[5] = {request, status, 0, 0, async ? kPianoAneAsyncFinal : 0};
    const kern_return_t kr = IOConnectCallMethod(l->conn, kPianoAneSelComplete, in, 5, len ? out : NULL, len, NULL, NULL, NULL, NULL);
    if (kr) { l->transport_errors++; fprintf(l->log, "complete request=%llu rc=0x%x\n", (unsigned long long)request, kr); }
    return kr ? -1 : 0;
}

// A request its caller does not wait for: the call returns now (the kext keeps the caller's wake port as async
// pending; a call the kext answered itself returned already), then the completion message with the result goes to the
// function and refcon the caller's own open named (the kext checks that both values came from that client). The kext
// signals the request's shared events before it sends the message.
static int op_complete_async(void *ctx, uint64_t request, uint32_t result, uint64_t callback, uint64_t refcon, const uint64_t *args, uint32_t nargs)
{
    Link *l = ctx;
    for (unsigned i = 0; i < kPianoAneMaxInFlight; i++) if (l->async[i] == request) l->async[i] = 0;
    const uint64_t done[5] = {request, 0, 0, 0, 0};
    kern_return_t kr = IOConnectCallMethod(l->conn, kPianoAneSelComplete, done, 5, NULL, 0, NULL, NULL, NULL, NULL);
    if (!kr) {
        const uint64_t in[5] = {request, result, 1, callback, refcon};
        kr = IOConnectCallMethod(l->conn, kPianoAneSelAsyncNotify, in, 5, args, nargs * sizeof *args, NULL, NULL, NULL, NULL);
    }
    if (kr) { l->transport_errors++; fprintf(l->log, "complete-async request=%llu rc=0x%x\n", (unsigned long long)request, kr); }
    return kr ? -1 : 0;
}

// The failure message of a call the kext answered, as its abort completion: the kext sends it when the call ends without
// this helper's own message (its exit or death, an error Complete, a deadline).
static int op_set_abort(void *ctx, uint64_t request, uint32_t result, uint64_t callback, uint64_t refcon, const uint64_t *args, uint32_t nargs)
{
    Link *l = ctx;
    const uint64_t in[4] = {request, result, callback, refcon};
    const kern_return_t kr = IOConnectCallMethod(l->conn, kPianoAneSelSetAbortCompletion, in, 4, args, nargs * sizeof *args, NULL, NULL, NULL, NULL);
    if (kr) { l->transport_errors++; fprintf(l->log, "set-abort request=%llu rc=0x%x\n", (unsigned long long)request, kr); }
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

static int op_extend(void *ctx, uint64_t request, uint32_t ms)
{
    Link *l = ctx;
    const uint64_t in[2] = {request, ms};
    uint64_t left = 0;
    uint32_t n = 1;
    return IOConnectCallMethod(l->conn, kPianoAneSelExtendDeadline, in, 2, NULL, 0, &left, &n, NULL, NULL) ? -1 : 0;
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

// The path of `name` in this binary's own folder. 0, or -1.
static int beside_me(const char *name, char *out, size_t n)
{
    char self[PATH_MAX], real[PATH_MAX];
    uint32_t len = sizeof self;
    return _NSGetExecutablePath(self, &len) || !realpath(self, real) || snprintf(out, n, "%s/%s", dirname(real), name) >= (int)n ? -1 : 0;
}

// One record from the kext. 0, or -1 when it is not what this version of the interface says. An announcement of a call
// the kext answered is no call: its failure message is set (ah_announced) and the call itself comes later.
static int handle(Link *l, AHCore *core, const Record *rec, unsigned long *handled, unsigned long *announced)
{
    PianoAneRequestHeader h;
    if (rec->bytes < sizeof h) { fprintf(l->log, "wait returned %zu bytes\n", rec->bytes); return -1; }
    memcpy(&h, rec->data, sizeof h);
    if (h.size != sizeof h || h.inlineBytes > rec->bytes - sizeof h || h.inlineBytes > kPianoAneMaxInline) { fprintf(l->log, "wait header size=%u inline=%u got=%zu\n", h.size, h.inlineBytes, rec->bytes); return -1; }
    if (h.kind == kPianoAneKindClientClosed) { ah_client_closed(core, h.clientId); return 0; }
    if (h.kind == kPianoAneKindCallCancelled) { ah_cancelled(core, h.requestId); return 0; }
    if (h.kind != kPianoAneKindCall) { fprintf(l->log, "unknown request kind %u\n", h.kind); return 0; }
    const int announce = (h.flags & kPianoAneRequestAnnounce) != 0;
    for (unsigned i = 0; !announce && h.flags & kPianoAneRequestAsync && i < kPianoAneMaxInFlight; i++) if (!l->async[i]) { l->async[i] = h.requestId; break; }
    AHRequest r = {.request_id = h.requestId, .client_id = h.clientId, .pid = h.pid, .path = h.path, .selector = h.selector,
                   .scalar_in_count = h.scalarInCount, .struct_in = h.inlineBytes, .struct_out = h.structOut, .inl = rec->data + sizeof h,
                   .answered = (h.flags & kPianoAneRequestAnswered) != 0};
    memcpy(r.process, h.process, sizeof r.process);
    r.process[sizeof r.process - 1] = 0;
    memcpy(r.scalar_in, h.scalarIn, sizeof r.scalar_in);
    if (announce) { ah_announced(core, &r); ++*announced; return 0; }
    ah_handle(core, &r);
    ++*handled;
    return 0;
}

// Wait until there is something to do: a call, a child's answer, a signal, or the time.
static void wait_for_work(const Link *l, const AHCore *core, double at_most)
{
    struct pollfd p[1 + kAHMaxFds] = {{.fd = l->wake[0], .events = POLLIN}};
    int fds[kAHMaxFds];
    const int n = ah_fds(core, fds);
    double wait = ah_wake(core);
    char drain[256];
    for (int i = 0; i < n; i++) p[1 + i] = (struct pollfd){.fd = fds[i], .events = POLLIN};
    if (wait > at_most) wait = at_most;
    if (poll(p, (nfds_t)(1 + n), wait > 0 ? (int)(wait * 1e3) + 1 : 0) > 0 && p[0].revents) while (read(l->wake[0], drain, sizeof drain) == sizeof drain) {}
}

// The log never grows past about 2 MB: over 1 MB it becomes NAME.1 (in the place of the last one) and a new one starts under
// the same descriptor, which the children started from then on get too. Only for a file.
static void limit_log(FILE *log)
{
    enum { kMost = 1 << 20 };
    struct stat st;
    char path[PATH_MAX], old[PATH_MAX + 2];
    if (fstat(fileno(log), &st) || !S_ISREG(st.st_mode) || st.st_size <= kMost || fcntl(fileno(log), F_GETPATH, path)) return;
    snprintf(old, sizeof old, "%s.1", path);
    fflush(log);
    if (rename(path, old)) return;
    const int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, st.st_mode & 0777);
    if (fd < 0) return;                                        // it goes on in the old one
    dup2(fd, fileno(log));
    close(fd);
}

// This kext sends client calls here only after SetReady(1): attaching alone changes nothing for any client.
static int forwards_when_ready(io_service_t service)
{
    const CFTypeRef v = IORegistryEntryCreateCFProperty(service, CFSTR("ForwardsWhenReady"), kCFAllocatorDefault, 0);
    const int yes = v == kCFBooleanTrue;
    if (v) CFRelease(v);
    return yes;
}

typedef struct {
    uint64_t ane_type;
    const char *arch, *routes, *log_path, *trace_dir;
    unsigned trace_calls;
    int ready_seconds, attach_only, without_dsp;
    ASConfig store;
} Options;

// 0, or -1 when an argument is not one of this build's.
static int read_options(int argc, char **argv, Options *o)
{
#ifdef PIANO_ANE_TEST_OPTIONS
    for (int i = 1; i < argc; i++) {
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(argv[i], "--attach-only")) { o->attach_only = 1; continue; }
        if (!strcmp(argv[i], "--without-dsp")) { o->without_dsp = 1; continue; }       // no gate: the CPU child alone serves
        if (!v) { fprintf(stderr, "piano-aned-helper: %s needs a value\n", argv[i]); return -1; }
        if (!strcmp(argv[i], "--ane-type")) o->ane_type = strtoull(v, NULL, 0);
        else if (!strcmp(argv[i], "--arch")) o->arch = v;
        else if (!strcmp(argv[i], "--store")) o->store.store_root = v;
        else if (!strcmp(argv[i], "--daemon-root")) { if (o->store.n_roots < kASMaxRoots) o->store.daemon_root[o->store.n_roots++] = v; }
        else if (!strcmp(argv[i], "--routes")) o->routes = v;
        else if (!strcmp(argv[i], "--ready-seconds")) o->ready_seconds = atoi(v);
        else if (!strcmp(argv[i], "--log")) o->log_path = v;
        else if (!strcmp(argv[i], "--trace")) o->trace_dir = v;
        else if (!strcmp(argv[i], "--trace-calls")) o->trace_calls = (unsigned)strtoul(v, NULL, 0);
        else { fprintf(stderr, "piano-aned-helper: unknown option %s\n", argv[i]); return -1; }
        i++;
    }
    if (!o->ane_type || o->ane_type > 0xffffffffu || strlen(o->arch) >= kPianoAneArchBytes) { fprintf(stderr, "piano-aned-helper: bad --ane-type / --arch\n"); return -1; }
#else
    (void)o;
    if (argc > 1) { fprintf(stderr, "piano-aned-helper: %s: this build takes no option but --version\n", argv[1]); return -1; }
#endif
    return 0;
}

// The control connection. -1: attached; else this process's exit status.
static int attach(Link *l)
{
    // The service may be published late at boot, and another helper may be on its way out.
    kern_return_t kr = KERN_SUCCESS;
    for (const double end = aw_awake() + 5; !g_stop; usleep(100000)) {
        const io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(kPianoAneControlClass));
        if (service) {
            const int forwards = forwards_when_ready(service);
            if (forwards && !g_stop) kr = IOServiceOpen(service, mach_task_self(), 0, &l->conn);
            IOObjectRelease(service);
            if (!forwards) { fprintf(l->log, "this kernel's PianoAne has no ForwardsWhenReady: attaching would change what clients get; nothing to do\n"); return 0; }
            if (g_stop) return 0;
            if (!kr) break;
            if (kr != kIOReturnExclusiveAccess) { fprintf(l->log, "open rc=0x%x\n", kr); return 1; }
        }
        if (aw_awake() >= end) { fprintf(l->log, "%s %s after 5 s\n", kPianoAneControlClass, service ? "busy (one helper at a time)" : "absent"); return 1; }
    }
    if (g_stop) return 0;
    uint64_t hello_in = kPianoAneControlVersion, hello[4] = {0};
    uint32_t n = 4;
    kr = IOConnectCallMethod(l->conn, kPianoAneSelHello, &hello_in, 1, NULL, 0, hello, &n, NULL, NULL);
    if (kr || !n || hello[0] != kPianoAneControlVersion) {
        // The kext answers another version with Unsupported and no numbers. No answer at all is no refusal.
        const int another = kr == kIOReturnUnsupported || (!kr && n);
        fprintf(l->log, "hello rc=0x%x kext-version=%llu helper-version=%u; %s\n", kr, (unsigned long long)hello[0], kPianoAneControlVersion, another ? "nothing to do" : "another try may help");
        return another ? 0 : 1;
    }
    fprintf(l->log, "attached pid=%d version=%llu max-in-flight=%llu max-copy=%llu\n", (int)getpid(), (unsigned long long)hello[0], (unsigned long long)hello[1], (unsigned long long)hello[2]);
    return -1;
}

static kern_return_t set_ready(Link *l, int ready, uint64_t ane_type, const char *arch)
{
    char text[kPianoAneArchBytes] = {0};
    const uint64_t in[2] = {(uint64_t)ready, ready ? ane_type : 0};
    if (ready) snprintf(text, sizeof text, "%s", arch);
    return IOConnectCallMethod(l->conn, kPianoAneSelSetReady, in, 2, ready ? text : NULL, ready ? sizeof text : 0, NULL, NULL, NULL, NULL);
}

static void end_taking(Link *l, pthread_t taker)
{
    g_stop = 1;
    for (kern_return_t ended = KERN_SUCCESS; !ended; usleep(10000)) {      // a signal ends its wait in the kext
        pthread_kill(taker, SIGTERM);
        free(next_record(l, &ended));
    }
    pthread_join(taker, NULL);
}

// Attached and not ready, until the stop signal: no engine is published and no call comes. Only a closing client's notice may
// still be under way. Returns this process's exit status.
static int rest(Link *l, const char *why)
{
    pthread_t taker;
    int status = 0;
    fprintf(l->log, "not ready: %s; no engine is offered until the next start\n", why);
    if (pthread_create(&taker, NULL, take_calls, l)) { fprintf(l->log, "no thread\n"); return 1; }
    while (!g_stop && !status) {
        kern_return_t kr;
        PianoAneRequestHeader h;
        char drain[256];
        Record *r = next_record(l, &kr);
        if (kr) { fprintf(l->log, "wait rc=0x%x\n", kr); status = 1; continue; }
        if (!r) {
            struct pollfd p = {l->wake[0], POLLIN, 0};
            if (poll(&p, 1, -1) > 0) while (read(l->wake[0], drain, sizeof drain) == sizeof drain) {}
            continue;
        }
        if (r->bytes >= sizeof h && (memcpy(&h, r->data, sizeof h), h.kind == kPianoAneKindCall)) { fprintf(l->log, "a client's call while not ready\n"); status = 1; }
        free(r);
    }
    if (g_stop) status = 0;
    end_taking(l, taker);
    return status;
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--version")) { printf("piano-aned-helper advertise=%d control=%d\n", kAdvertise, kPianoAneControlVersion); return 0; }
    // The engine class we present. h16: the class whose compiler input the executor is measured to run (four system
    // networks, tablet 12-22 12:41). Under h17s the same subject-lifting network arrives with a unit kind (NeuronCustom)
    // we hold no sample of yet (tablet 12-22 17:32), so h17s waits for that sample.
    Options o = {.ane_type = 0xd0, .arch = "h16", .trace_calls = 400, .store = {.store_root = PIANO_ANE_STORE}};
    if (read_options(argc, argv, &o)) return 2;
    if (!o.store.n_roots) {
        o.store.daemon_root[0] = "/Library/Caches/com.apple.aned";
        o.store.daemon_root[1] = "/Library/Caches/com.apple.aneuserd";
        o.store.n_roots = 2;
    }
    // From here on a stop signal ends every wait.
    Link link = {.lock = PTHREAD_MUTEX_INITIALIZER};
    link.last = &link.first;
    if (pipe(link.wake) || fcntl(link.wake[0], F_SETFL, O_NONBLOCK) || fcntl(link.wake[1], F_SETFL, O_NONBLOCK)) { fprintf(stderr, "pipe: %s\n", strerror(errno)); return 1; }
    fcntl(link.wake[0], F_SETFD, FD_CLOEXEC); fcntl(link.wake[1], F_SETFD, FD_CLOEXEC);
    g_wake = link.wake[1];
    struct sigaction sa = {0};
    sa.sa_handler = on_stop; sigaction(SIGTERM, &sa, NULL); sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = on_dump; sigaction(SIGUSR1, &sa, NULL);

    FILE *log = link.log = o.log_path ? fopen(o.log_path, "a") : stderr;
    if (!log) { fprintf(stderr, "piano-aned-helper: %s: %s\n", o.log_path, strerror(errno)); return 1; }
    setvbuf(log, NULL, _IOLBF, 0);
    limit_log(log);
    fprintf(log, "start pid=%d advertise=%d control=%d\n", (int)getpid(), kAdvertise, kPianoAneControlVersion);

    int status = attach(&link);
    if (status >= 0) { if (link.conn) IOServiceClose(link.conn); fprintf(log, "exit stop=%d status=%d\n", g_stop, status); return status; }
    kern_return_t kr = set_ready(&link, 0, 0, NULL);               // what a helper before this one said holds no more
    if (kr) { fprintf(log, "not-ready rc=0x%x\n", kr); IOServiceClose(link.conn); return 1; }

    char cpu[PATH_MAX], dsp[PATH_MAX], mark[PATH_MAX], why[200] = "";
    AHChildren children = {.cpu = cpu, .dsp = dsp};
    if (beside_me("piano-ane-cpu", cpu, sizeof cpu) || access(cpu, X_OK)) { fprintf(log, "no piano-ane-cpu beside this binary; nothing to do\n"); IOServiceClose(link.conn); return 0; }
    const int gate = !o.attach_only && !o.without_dsp;             // always, in the installed program
    if (beside_me("piano-ane-dsp", dsp, sizeof dsp) || access(dsp, X_OK)) {
        children.dsp = NULL;
        if (gate) snprintf(why, sizeof why, "no piano-ane-dsp beside this binary");
    }
    if (gate && ga_switched_off()) snprintf(why, sizeof why, "switched off by %s", PIANO_ANE_DISABLED);
    snprintf(mark, sizeof mark, "%s.proof", o.store.store_root);
    int marked = 0;
    if (gate && !why[0]) {
        const int up = ga_wait_for_fastrpc(log, link.wake[0], &g_stop);
        if (!up) snprintf(why, sizeof why, "the FastRPC service is not serving");
        else if (up > 0 && !(marked = !ga_proof_begins(log, mark))) snprintf(why, sizeof why, "no proof of the DSP");
    }
#ifdef PIANO_ANE_CPU_INJECT
    extern char **environ;
    children.env = (const char *const *)environ;               // test build: the child reads its failures from there
#endif
    const AHTransport transport = {&link, op_complete, op_copy_in, op_copy_out, op_map_surface, op_unmap, op_complete_async, op_extend, op_set_abort};
    AHCore *core = why[0] || g_stop ? NULL : ah_create(&transport, &o.store, &children, log);
    if (!core && !why[0] && !g_stop) snprintf(why, sizeof why, "the helper's store cannot be used");
    if (core && gate) {
        // The DSP child opens the session and proves it; the worker's own limit (20 s) ends a child that does neither.
        while (!ah_dsp_outlook(core) && !g_stop) { wait_for_work(&link, core, 1); ah_poll(core); }
        if (ah_dsp_outlook(core) != 1 && !g_stop) {
            snprintf(why, sizeof why, "the DSP did not pass its proof");
            ah_destroy(core);
            core = NULL;
        }
    }
    if (marked) ga_proof_ended(mark);
    if (!core) {
        status = g_stop ? 0 : rest(&link, why);
        IOServiceClose(link.conn);
        fprintf(log, "exit stop=%d status=%d\n", g_stop, status);
        return status;
    }
    if (o.trace_dir) ah_set_trace(core, o.trace_dir, o.trace_calls);

    int ready = 0;
    if (!o.attach_only && !g_stop) {
        const int stale = as_drop_stale(&o.store, NULL);       // nothing loads from the daemon's cache yet
        if (stale) fprintf(log, "daemon cache: %d old program%s without the compiler's input removed, to be compiled again\n", stale, stale == 1 ? "" : "s");
        kr = set_ready(&link, 1, o.ane_type, o.arch);
        fprintf(log, "ready ane-type=0x%llx arch=%s rc=0x%x\n", (unsigned long long)o.ane_type, o.arch, kr);
        if (kr) { ah_destroy(core); IOServiceClose(link.conn); return 1; }
        ready = 1;
    }
    const double start = aw_now();
    double routes_written = 0;
    unsigned long handled = 0, announced = 0;
    int news = 0;                                              // since the route table was written
    pthread_t taker;
    const int taking = !pthread_create(&taker, NULL, take_calls, &link);
    if (!taking) fprintf(log, "no thread\n");
    while (taking && !g_stop) {
        double until = 1;
        if (ready && o.ready_seconds) {
            if (aw_now() - start >= o.ready_seconds) {
                kr = set_ready(&link, 0, 0, NULL);
                fprintf(log, "not-ready after %d s rc=0x%x handled=%lu\n", o.ready_seconds, kr, handled);
                ready = 0;
            }
        } else if (!o.routes || !news) until = 3600;             // nothing to do by the clock but what the core asks for
        if (g_dump || (o.routes && news && aw_now() - routes_written >= 1)) {
            g_dump = news = 0;
            write_routes(core, o.routes);
            if (!o.routes) ah_write_routes(core, log);
            routes_written = aw_now();
        }
        news |= ah_poll(core);
        limit_log(log);
        Record *r = next_record(&link, &kr);
        if (kr) { fprintf(log, "wait rc=0x%x\n", kr); break; }
        if (!r) { wait_for_work(&link, core, until); continue; }
        const int bad = handle(&link, core, r, &handled, &announced);
        free(r);
        news = 1;
        if (bad) break;
    }
    const int stopped = g_stop;
    // Leaving: the kext withdraws the device when the control connection closes; say so first for a clean log.
    if (ready) set_ready(&link, 0, 0, NULL);
    write_routes(core, o.routes);
    fprintf(log, "exit handled=%lu announced=%lu transport-errors=%u\n", handled, announced, link.transport_errors);
    ah_write_routes(core, log);
    ah_destroy(core);
    if (taking) end_taking(&link, taker);
    IOServiceClose(link.conn);
    return stopped ? 0 : 1;
}
