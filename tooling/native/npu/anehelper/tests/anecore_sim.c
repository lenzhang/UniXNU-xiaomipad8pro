// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host simulator for the helper's request handling: a fake transport (caller memory as named ranges, surfaces as
// exact-size heap blocks so that the sanitizers see any byte written outside them) replays the call sequence measured
// on a Mac: create on the regular path, open and request on the direct path. The children are the real programs:
// piano-ane-cpu with the system's runtime, and piano-ane-dsp with the skeleton on a model of the DSP's units.
// usage: anecore_sim DAEMON_ROOT STORE_ROOT CACHE_ID[,CACHE_ID...] OUTDIR CASE [input.f32 ...]
// CASE: ok | subset | short-surface | bad-handle | dup-symbol | sym-range | no-id | id-in-path | copyin-fail | destroy |
//       populate-short | prepare-bad-handle | map-many | events-answered | events-answered-fail | events-answered-no-target | copyout-fail | map-fail | no-wait | no-wait-no-target | cancel | cancel-create
// events-answered*: the request names a list of shared events and the kext answered it (PianoAne control version 2): it is
// announced first (the helper sets its failure message as the abort completion), the list is the kext's (the simulator
// refuses a read of it and counts the attempts), the outcome goes by the message (-fail: a surface too short;
// -no-target: the open named no completion target, so no failure message either).
// copyout-fail / map-fail: the transport refuses the call (what a detaching control connection or a request cancelled
// under a map looks like to the helper): the program is not kept, nothing is written, every earlier map is released.
// cancel: the first round's caller goes away as soon as its request is in the helper's hands; cancel-create: the
// caller of the create does, and the simulator ends when the helper has nothing left to do.
// The inputs are given in the order of the symbols (names by bytes); each output of the last round is written to
// OUTDIR/NAME.f32 (NAME without "@output" and with "_" for "/"; for more than one client: OUTDIR/<client>-NAME.f32).
// ANECORE_SIM_CPU: the CPU child (default: piano-ane-cpu beside the simulator). ANECORE_SIM_DSP: the DSP child.
// Both inherit the environment (their failures on demand).
// ANECORE_SIM_SET: "," between settings: CHILD.name=value of AWConfig (CHILD: cpu, cpu-proof, dsp), name=value of AHChildren.
// ANECORE_SIM_IDENTITY / ANECORE_SIM_OPEN: the program name in the create arguments, and files (':' between them) the
// simulator holds open as the client that is loading the model; the arguments then name this process as the client.
// ANECORE_SIM_FILE: the compiled file the create arguments name (at 0x984); ANECORE_SIM_FILE_UNENDED: its field has no
// NUL (the path, then '/' to the field's end); ANECORE_SIM_ARGS_LEN: the create arguments are so many bytes.
// ANECORE_SIM_PROGRAMS (every model is created so many times, as by so many client processes), ANECORE_SIM_PROCEDURE:
// the procedure a client asks for; ANECORE_SIM_SURF_PROCEDURE: the procedure whose tensors size (and fill) its surfaces
// (default: the same; another one sends surfaces of the wrong size).
// ANECORE_SIM_SHARE=N: one program, N clients: client k asks for its procedure k. ANECORE_SIM_AGAIN=LINE:TEXT: at the end the
// first program is destroyed, created again and prepared, and the end waits until the core's state line has the text.
// Requests: ANECORE_SIM_ROUNDS; the clients take turns, or with ANECORE_SIM_BURST each round is a request of every
// client at the same time (the creates then also are). ANECORE_SIM_PAUSE_MS: before every round but the first.
// ANECORE_SIM_IDLE=ROUND:MS[,ROUND:MS...] (up to 4): the client is away so long before that round (ROUND = the number of
// rounds: after the last), while the helper runs on. With ANECORE_SIM_ROUNDS each round also has a line with its time.
// ANECORE_SIM_PATIENCE: seconds for any one answer (120) and any one event. ANECORE_SIM_LATE=MS: the core sees an answer only when the
// child that gave it has ended too (if it does within that time), as on a busy machine.
// Events instead of times: ANECORE_SIM_UNTIL=LINE:TEXT: where ANECORE_SIM_PAUSE_MS would pause, wait until the core's state line
// of that name has the text ("cpu:state=resting"); ANECORE_SIM_UP=LINE:TEXT: the same in the place of ANECORE_SIM_UP_MS (the
// most the start waits for the DSP child); ANECORE_SIM_CANCEL_AT=FILE: CASE cancel's caller goes away when the file is gone
// (a child removes it when it does a failure on demand). An event that does not come ends the simulator with status 3.
// ANECORE_SIM_RECOVER: from this round on wait while the DSP session is being opened or is down before its retry time
// (until it is up, or a request may open it: idle, or past the retry time; the round then runs and may open it).
// ANECORE_SIM_KILL_CHILD=CHILD:ROUND: the child gets SIGKILL before the round. Every round has other input values, and its line has a digest of all bytes of all
// output surfaces, so that a round can be compared with one that ran elsewhere.
// ANECORE_SIM_TAKE_NAMES: another process was here first and holds the shared-memory names that the pid and a counter
// make. ANECORE_SIM_LEAVE=N: the helper stops as soon as N programs are at work in the CPU child.
// ANECORE_SIM_FORGET: every client destroys its program as soon as it has it; the end waits until the store was cleaned.
// The hooked build (-Dopenat=sim_openat -Darc4random_buf=sim_random) only: ANECORE_SIM_SLOW=FOLDER/FILE: opening that
// file of a model takes until every other create has its answer and those that wait for it were told to go on waiting.
// ANECORE_SIM_SAME_RANDOM=N: the first N names of shared memory are the same, and that one is taken.
// ANECORE_SIM_ASLEEP=CHILD:ROUND, in a build with -Dclock_gettime=sim_clock_gettime: the system sleeps for an hour while the
// child has the round's request: the child stands still, CLOCK_MONOTONIC runs on, CLOCK_UPTIME_RAW does not.
// ANECORE_SIM_STUCK: no child leaves when the helper ends (all are stopped).
// The last line says what is left after the core is gone: descriptors, shared mappings, children.
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <libproc.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach-o/dyld.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../aneabi.h"
#include "../anecore.h"
#include "../anecpu.h"

extern char **environ;

enum { kArgsAddr = 0x100000000ull, kOutAddr = 0x200000000ull, kBufAddr = 0x300000000ull, kEventsAddr = 0x400000000ull, kEach = 0x1000000 };      // per client: one of each
enum { kMaxClients = 48, kMaxSurf = 4096, kMaxAnswers = 4096 };

typedef struct {
    uint8_t args[kAneCreateArgsBytes], out[kAneCreateOutBytes];
    uint8_t *buf;                    // the description buffer, an exact-size heap block
    uint64_t buf_len;
    int out_read;                    // the current call has read the create output (the transport's rule: a range
                                     // may be written only when the bytes the helper was given or has read name it)
    uint64_t handle;
    uint32_t n_in, n_out, n_proc;
    uint64_t id;                     // its pending call
    int first_surf, base_in, base_out;
    const char *model;               // its cache identifier
    APProgram ports;
    uint8_t *req;
    int procedure, surf_proc;
} Client;

typedef struct {
    int completes, extended, messages; uint32_t status, len, result; uint64_t callback, refcon, args[16]; uint8_t reply[kAneMapBytes];
    int aborts; uint32_t abort_result; uint64_t abort_callback, abort_refcon, abort_args[16];        // the failure message set
} Answer;

typedef struct {
    int list_reads;                                 // reads of a request's list of shared events (the kext's)
    int fail_copy_in, fail_copy_out, fail_map_after;   // fail_map_after: maps that succeed before one is refused (-1: never)
    int maps_done;
    Client client[kMaxClients];
    struct { uint32_t id; uint8_t *bytes; uint64_t len; int mapped; } surf[kMaxSurf];
    int n_surf;
    Answer answer[kMaxAnswers];
    uint64_t last_id;
} Sim;

static AHCore *g_core;

static Answer *answer(Sim *s, uint64_t request) { if (request < 1 || request >= kMaxAnswers) abort(); return &s->answer[request]; }

static int sim_complete(void *ctx, uint64_t request, uint32_t status, const void *out, uint32_t len)
{
    Answer *a = answer(ctx, request);
    a->completes++; a->status = status; a->len = len;
    if (len > sizeof a->reply) return -1;
    if (len) memcpy(a->reply, out, len);
    return 0;
}

static int sim_complete_async(void *ctx, uint64_t request, uint32_t result, uint64_t callback, uint64_t refcon, const uint64_t *args, uint32_t nargs)
{
    Answer *a = answer(ctx, request);
    if (nargs > 16) return -1;
    a->completes++; a->status = 0; a->len = 0; a->messages++; a->result = result;
    a->callback = callback; a->refcon = refcon;
    memcpy(a->args, args, nargs * sizeof *args);
    return 0;
}

static int sim_extend(void *ctx, uint64_t request, uint32_t ms) { answer(ctx, request)->extended += ms > 0; return 0; }

static int sim_set_abort(void *ctx, uint64_t request, uint32_t result, uint64_t callback, uint64_t refcon, const uint64_t *args, uint32_t nargs)
{
    Answer *a = answer(ctx, request);
    if (nargs > 16 || a->completes) return -1;              // only before the call is answered by the helper
    a->aborts++; a->abort_result = result; a->abort_callback = callback; a->abort_refcon = refcon;
    memcpy(a->abort_args, args, nargs * sizeof *args);
    return 0;
}

static Client *client_at(Sim *s, uint64_t address, uint64_t area) { return address < area || (address - area) / kEach >= kMaxClients ? NULL : &s->client[(address - area) / kEach]; }

static int sim_copy_in(void *ctx, uint64_t request, uint64_t address, void *buf, uint32_t len)
{
    Sim *s = ctx;
    if (address == kEventsAddr) { s->list_reads++; return -1; }
    Client *c = client_at(s, address, address >= kOutAddr ? kOutAddr : kArgsAddr);
    if (s->fail_copy_in || answer(s, request)->completes || !c || address % kEach) return -1;
    if (address >= kOutAddr) { if (len > sizeof c->out) return -1; memcpy(buf, c->out, len); c->out_read = 1; return 0; }
    if (len > sizeof c->args) return -1;
    memcpy(buf, c->args, len);
    return 0;
}

static int sim_copy_out(void *ctx, uint64_t request, uint64_t address, const void *buf, uint32_t len)
{
    Sim *s = ctx;
    Client *c = client_at(s, address, address >= kBufAddr ? kBufAddr : kOutAddr);
    if (s->fail_copy_out || answer(s, request)->completes || !c || len > 1 << 20) return -1;             // the transport's limit for one copy
    const uint64_t at = address % kEach;
    if (address >= kBufAddr) { if (!c->out_read || !c->buf || at + len > c->buf_len) return -1; memcpy(c->buf + at, buf, len); return 0; }
    if (at || len > sizeof c->out) return -1;
    memcpy(c->out, buf, len);
    return 0;
}

static int sim_map(void *ctx, uint64_t request, uint32_t id, int writable, AHSurface *out)
{
    Sim *s = ctx;
    (void)writable;
    if (answer(s, request)->completes || (s->fail_map_after >= 0 && s->maps_done++ >= s->fail_map_after)) return -1;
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
    if (token < 1 || token > (uint64_t)s->n_surf || s->surf[token - 1].mapped < 1) abort();          // given back twice
    s->surf[token - 1].mapped--;
    return 0;
}

static uint64_t at(const APPort *p, int n, int c, int d, int y, int x)
{
    return (uint64_t)(n * p->batch) + (uint64_t)(c / p->interleave * p->plane) + (uint64_t)(d * p->depth) + (uint64_t)(y * p->row) + (uint64_t)(x * p->interleave + c % p->interleave) * (uint64_t)p->elem_bytes;
}
#define EACH(p) for (int n = 0; n < (p)->n; n++) for (int c = 0; c < (p)->c; c++) for (int d = 0; d < (p)->d; d++) for (int y = 0; y < (p)->h; y++) for (int x = 0; x < (p)->w; x++)

static int env_int(const char *name, int fallback) { return getenv(name) ? atoi(getenv(name)) : fallback; }
#define kPatience env_int("ANECORE_SIM_PATIENCE", 120)          // seconds for any one answer

static int open_descriptors(void)
{
    int n = 0;
    for (int fd = 0; fd < 256; fd++) n += fcntl(fd, F_GETFD) >= 0;
    return n;
}

// Mappings made with MAP_SHARED, whether or not another process still has the memory (the region's share mode would say
// "private" again once the child is gone).
static int shared_mappings(void)
{
    mach_vm_address_t where = 0;
    mach_vm_size_t size;
    int n = 0;
    for (;; where += size) {
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t object = MACH_PORT_NULL;
        if (mach_vm_region(mach_task_self(), &where, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &count, &object)) return n;
        n += info.inheritance == VM_INHERIT_SHARE;
    }
}

// ---- the hooked build

static struct { pthread_mutex_t lock; pthread_cond_t change; int held, released; } g_slow = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0};
static int slow_files(int release)
{
    pthread_mutex_lock(&g_slow.lock);
    if (release) { g_slow.released = 1; pthread_cond_broadcast(&g_slow.change); }
    const int n = g_slow.released ? 0 : g_slow.held;
    pthread_mutex_unlock(&g_slow.lock);
    return n;
}
#ifdef openat
extern int system_openat(int at, const char *rel, int flags, ...) __asm("_openat");
int openat(int at, const char *rel, int flags, ...)
{
    const char *want = getenv("ANECORE_SIM_SLOW"), *file = want ? strrchr(want, '/') : NULL;
    char folder[PATH_MAX];
    va_list ap;
    va_start(ap, flags);
    const int mode = flags & O_CREAT ? va_arg(ap, int) : 0;
    va_end(ap);
    if (file && at != AT_FDCWD && !strcmp(rel, file + 1) && !fcntl(at, F_GETPATH, folder) && strstr(folder, "slow")) {
        if (pthread_main_np()) { if (!g_slow.released) printf("sim: the service loop waits for a client's file\n"); }
        else {
            pthread_mutex_lock(&g_slow.lock);
            for (g_slow.held++; !g_slow.released;) pthread_cond_wait(&g_slow.change, &g_slow.lock);
            pthread_mutex_unlock(&g_slow.lock);
        }
    }
    return system_openat(at, rel, flags, mode);
}
#endif
#ifdef arc4random_buf
extern void system_random(void *to, size_t n) __asm("_arc4random_buf");
void arc4random_buf(void *to, size_t n)
{
    static _Atomic int same = -1;
    int none = -1;
    atomic_compare_exchange_strong(&same, &none, env_int("ANECORE_SIM_SAME_RANDOM", 0));
    if (n == 12 && same > 0) { same--; memset(to, 0, n); } else system_random(to, n);        // 12: the names of shared memory
}
#endif

// What the helper's service loop does.
static void turn(double most)
{
    struct pollfd p[kAHMaxFds];
    int fd[kAHMaxFds];
    const int n = ah_fds(g_core, fd);
    const double wake = ah_wake(g_core), wait = wake < most ? wake : most;
    for (int i = 0; i < n; i++) p[i] = (struct pollfd){.fd = fd[i], .events = POLLIN};
    // ANECORE_SIM_LATE: a busy machine. The core comes to an answer only when the child that gave it has ended too (if it does).
    if (poll(p, (nfds_t)n, wait > 0 ? (int)(wait * 1000) + 1 : 0) > 0 && getenv("ANECORE_SIM_LATE")) {
        siginfo_t ended = {0};
        for (const double end = aw_now() + env_int("ANECORE_SIM_LATE", 0) / 1e3; !waitid(P_ALL, 0, &ended, WEXITED | WNOHANG | WNOWAIT) && !ended.si_pid && aw_now() < end;) usleep(2000);
    }
    ah_poll(g_core);
}
static void idle(double seconds) { for (const double end = aw_now() + seconds; aw_now() < end;) turn(end - aw_now() > 0 ? end - aw_now() : 0); }

static uint64_t submit(Sim *s, AHRequest r)
{
    r.request_id = ++s->last_id;
    if (r.answered) ah_announced(g_core, &r);              // as the kext: the announcement before the call
    ah_handle(g_core, &r);
    return r.request_id;
}
// The end of a failed run. A child that hangs would outlive the simulator and keep its output open: whoever reads that waits for ever.
static void give_up(void)
{
    pid_t pids[8];
    ah_write_routes(g_core, stderr);
    const int n = proc_listchildpids(getpid(), pids, sizeof pids);
    for (int i = 0; i < n && i < 8; i++) kill(pids[i], SIGKILL);
    exit(3);
}

static Answer *finish(Sim *s, uint64_t id)
{
    for (const double end = aw_now() + kPatience; !answer(s, id)->completes; turn(1)) if (aw_now() > end) { fprintf(stderr, "sim: call %llu has no answer\n", (unsigned long long)id); give_up(); }
    return answer(s, id);
}
static Answer *call(Sim *s, AHRequest r) { return finish(s, submit(s, r)); }

static pid_t child_of(const char *name)
{
    pid_t pids[8];
    char path[PROC_PIDPATHINFO_MAXSIZE], want[1024];
    const char *of = !strcmp(name, "dsp") ? getenv("ANECORE_SIM_DSP") : getenv("ANECORE_SIM_CPU");
    if (!of || !realpath(of, want)) return 0;
    const int n = proc_listchildpids(getpid(), pids, sizeof pids);
    for (int i = 0; i < n && i < 8; i++) if (proc_pidpath(pids[i], path, sizeof path) > 0 && !strcmp(path, want)) return pids[i];
    return 0;
}

static void kill_child(const char *name)
{
    const pid_t pid = child_of(name);
    if (!pid) return;
    printf("sim: child killed\n");
    kill(pid, SIGKILL);
    for (const double end = aw_now() + kPatience; !kill(pid, 0) && aw_now() < end;) turn(0.01);       // until the core has seen its end
}

// A number in one of the state lines.
static int state(const char *line_of, const char *field_of)
{
    char *text = NULL, want[40];
    size_t len = 0;
    int n = -1;
    FILE *f = open_memstream(&text, &len);
    ah_write_routes(g_core, f);
    fclose(f);
    snprintf(want, sizeof want, "%s ", line_of);
    const char *line = strstr(text, want), *field = line ? strstr(line, field_of) : NULL;
    if (field) n = atoi(field + strlen(field_of));
    free(text);
    return n;
}

// ANECORE_SIM_ASLEEP: the child stands still from before the request; once the helper has given it the run, an hour passes.
static double g_slept;
static pid_t stand_still(const char *name)
{
    const pid_t pid = child_of(name);
    if (pid) kill(pid, SIGSTOP);
    return pid;
}
static void sleep_and_wake(const char *name, pid_t pid)
{
    for (int i = 0; i < 100 && state(name, " at_work=") < 1; i++) turn(0.02);
    printf("sim: asleep with at_work=%d stopped=%d\n", state(name, " at_work="), pid > 0);
    g_slept = 3600;
    for (int i = 0; i < 20; i++) turn(0.01);                          // awake again: the helper runs before the child does
    if (pid) kill(pid, SIGCONT);
}
#ifdef clock_gettime
extern int system_clock_gettime(clockid_t clock, struct timespec *t) __asm("_clock_gettime");
int clock_gettime(clockid_t clock, struct timespec *t)
{
    const int rc = system_clock_gettime(clock, t);
    if (clock == CLOCK_MONOTONIC) t->tv_sec += (time_t)g_slept;
    return rc;
}
#endif

// Until a state line has a text; what: "LINE:TEXT".
static int shows(const char *what)
{
    char *text = NULL, want[80];
    size_t len = 0;
    FILE *f = open_memstream(&text, &len);
    ah_write_routes(g_core, f);
    fclose(f);
    const char *wanted = strchr(what, ':');
    if (!wanted) abort();
    snprintf(want, sizeof want, "%.*s ", (int)(wanted - what), what);
    char *line = strncmp(text, want, strlen(want)) ? NULL : text;
    for (char *p = text; !line && (p = strchr(p, '\n')); p++) if (!strncmp(p + 1, want, strlen(want))) line = p + 1;
    if (line) line[strcspn(line, "\n")] = 0;
    const int found = line && strstr(line, wanted + 1);
    free(text);
    return found;
}
static void until(const char *what)
{
    for (const double end = aw_now() + kPatience; !shows(what); turn(0.05)) if (aw_now() > end) { fprintf(stderr, "sim: never: %s\n", what); give_up(); }
}
static void until_gone(const char *file)
{
    for (const double end = aw_now() + kPatience; !access(file, F_OK); turn(0.01)) if (aw_now() > end) { fprintf(stderr, "sim: still there: %s\n", file); give_up(); }
}
static void pause_for(int ms)
{
    if (getenv("ANECORE_SIM_UNTIL")) until(getenv("ANECORE_SIM_UNTIL")); else idle(env_int("ANECORE_SIM_PAUSE_MS", ms) / 1e3);
}

static void take_names(int take)
{
    static const char *const of[] = {"cpu", "cpu-pr", "dsp"};
    for (int k = 0; k < 3; k++) for (int i = 0; i < 100; i++) {
        char name[31];
        snprintf(name, sizeof name, "/piano-ane.%d.%s.%d", (int)getpid(), of[k], i);
        if (!take) { shm_unlink(name); continue; }
        const int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd >= 0) close(fd);
    }
    static const char zero[] = "/pane.000000000000000000000000";
    if (getenv("ANECORE_SIM_SAME_RANDOM")) { if (take) close(shm_open(zero, O_RDWR | O_CREAT, 0600)); else shm_unlink(zero); }
}

static void fill_input(uint8_t *bytes, const APPort *p, const float *in, float gain)
{
    EACH(p) {
        const float fv = *in++ * gain;
        const _Float16 h = (_Float16)fv;
        uint8_t *to = bytes + at(p, n, c, d, y, x);
        if (p->elem_bytes == 1) *to = (uint8_t)(fv < 255 ? fv : 255);
        else if (p->elem_bytes == 4) memcpy(to, &fv, 4);
        else memcpy(to, &h, 2);
    }
}

static void write_output(const char *path, const APPort *p, const uint8_t *bytes)
{
    FILE *f = fopen(path, "wb");
    if (!f) { fprintf(stderr, "sim: cannot write %s\n", path); exit(1); }
    EACH(p) {
        _Float16 h = 0;
        float fv;
        memcpy(&h, bytes + at(p, n, c, d, y, x), p->elem_bytes > 1 ? 2 : 1);
        fv = (float)h;
        if (p->elem_bytes == 4) memcpy(&fv, bytes + at(p, n, c, d, y, x), 4);
        if (p->elem_bytes == 1) { const uint8_t b = bytes[at(p, n, c, d, y, x)]; fv = p->below_zero ? (float)(int8_t)b : b; }
        fwrite(&fv, 4, 1, f);
    }
    fclose(f);
}

// "," between NAME=VALUE; the item for this child, or for the core when child is NULL.
static double setting(const char *child, const char *name, double value)
{
    char set[500], want[80], *rest = set, *item;
    snprintf(set, sizeof set, "%s", getenv("ANECORE_SIM_SET") ? getenv("ANECORE_SIM_SET") : "");
    snprintf(want, sizeof want, "%s%s%s=", child ? child : "", child ? "." : "", name);
    while ((item = strsep(&rest, ","))) if (!strncmp(item, want, strlen(want))) return atof(item + strlen(want));
    return value;
}
static void tune(AWConfig *c)
{
#define SET(field, type) c->field = (type)setting(c->name, #field, (double)c->field)
    SET(lanes, int); SET(budget, uint64_t); SET(max_programs, int); SET(open_limit_s, double); SET(retry_s, double); SET(retry_max_s, double); SET(forget, int); SET(hold_s, double); SET(release_s, double); SET(idle_s, double);
#undef SET
}

static void u64(uint8_t *to, uint64_t v) { memcpy(to, &v, 8); }
static void u32(uint8_t *to, uint32_t v) { memcpy(to, &v, 4); }
static uint32_t g32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t g64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

static AHRequest regular(uint32_t selector, const void *in, uint32_t in_len, uint32_t out_len)
{
    return (AHRequest){.client_id = 1, .pid = 100, .process = "aned", .path = kAnePathRegular, .selector = selector, .struct_in = in_len, .struct_out = out_len, .inl = in};
}

int main(int argc, char **argv)
{
    if (argc < 6) { fprintf(stderr, "usage: anecore_sim DAEMON_ROOT STORE_ROOT CACHE_ID[,CACHE_ID] OUTDIR CASE [input.f32 ...]\n"); return 2; }
    const char *outdir = argv[4], *kase = argv[5];
    setvbuf(stdout, NULL, _IOLBF, 0);
    Sim *s = calloc(1, sizeof *s);
    // ---- the clients: every model so many times
    char *ids = strdup(argv[3]), *left = ids, *one;
    const char *model[kMaxClients];
    int models = 0, clients = 0;
    while (models < kMaxClients && (one = strsep(&left, ","))) model[models++] = one;
    for (int k = 0; k < env_int("ANECORE_SIM_PROGRAMS", 1); k++) for (int m = 0; m < models && clients < kMaxClients; m++) s->client[clients++].model = model[m];
    // ---- the core
    char beside[1100], real[1024];
    uint32_t len = sizeof beside;
    if (_NSGetExecutablePath(beside, &len) || !realpath(beside, real)) return 1;
    snprintf(beside, sizeof beside, "%s/piano-ane-cpu", dirname(real));
    if (!getenv("ANECORE_SIM_CPU")) setenv("ANECORE_SIM_CPU", beside, 1);
    const AHTransport t = {s, sim_complete, sim_copy_in, sim_copy_out, sim_map, sim_unmap, sim_complete_async, sim_extend, sim_set_abort};
    const ASConfig cfg = {.daemon_root = {"/nonexistent-root", argv[1]}, .n_roots = 2, .store_root = argv[2], .limit = (uint64_t)setting(NULL, "store_limit", 0),
                          .cache_version = getenv("ANECORE_SIM_CACHE_VERSION"), .cache_limit = (uint64_t)setting(NULL, "cache_limit", 0)};
    const AHChildren children = {.cpu = getenv("ANECORE_SIM_CPU"), .dsp = getenv("ANECORE_SIM_DSP"), 
                                 .dsp_limit_s = setting(NULL, "dsp_limit_s", 0), .cpu_limit_s = setting(NULL, "cpu_limit_s", 0), .proof_limit_s = setting(NULL, "proof_limit_s", 0),
                                 .env = (const char *const *)environ, .tune = tune};
    if (getenv("ANECORE_SIM_TAKE_NAMES")) take_names(1);
    const int descriptors = open_descriptors(), mappings = shared_mappings();
    g_core = ah_create(&t, &cfg, &children, stdout);
    if (!g_core) { fprintf(stderr, "sim: no core\n"); return 1; }
    if (getenv("ANECORE_SIM_UP")) until(getenv("ANECORE_SIM_UP"));
    else for (const double end = aw_now() + env_int("ANECORE_SIM_UP_MS", 60000) / 1e3; children.dsp && (ah_dsp_outlook(g_core) == 0 || ah_dsp_outlook(g_core) == -1) && aw_now() < end;) turn(0.05);
    if (getenv("ANECORE_SIM_TRACE")) ah_set_trace(g_core, getenv("ANECORE_SIM_TRACE"), 2);
    char *open_files = getenv("ANECORE_SIM_OPEN") ? strdup(getenv("ANECORE_SIM_OPEN")) : NULL, *rest = open_files, *name;
    while (rest && (name = strsep(&rest, ":"))) if (open(name, O_RDONLY) < 0) { fprintf(stderr, "sim: cannot open %s\n", name); return 1; }
    free(open_files);
    s->fail_copy_in = !strcmp(kase, "copyin-fail");
    s->fail_copy_out = !strcmp(kase, "copyout-fail");
    s->fail_map_after = !strcmp(kase, "map-fail") ? 1 : -1;

    // ---- the creates
    const int burst = getenv("ANECORE_SIM_BURST") != NULL, rounds = env_int("ANECORE_SIM_ROUNDS", 1), report = getenv("ANECORE_SIM_ROUNDS") != NULL;
    const double begun = aw_now();
    int served = 0;
    for (int k = 0; k < clients; k++) {
        Client *c = &s->client[k];
        const uint64_t place = (uint64_t)k * kEach;
        uint8_t dir[kAneDirBytes] = {0};
        u64(dir + kAneDirArgsAddr, kArgsAddr + place); u64(dir + kAneDirArgsLen, env_int("ANECORE_SIM_ARGS_LEN", sizeof c->args)); u64(dir + kAneDirOutAddr, kOutAddr + place);
        u64(dir + kAneDirOutLen, sizeof c->out);
        if (getenv("ANECORE_SIM_FILE")) {
            char *field = (char *)c->args + kAneCreateArgsModelPath;
            snprintf(field, kAneCreateArgsText, "%s", getenv("ANECORE_SIM_FILE"));
            if (getenv("ANECORE_SIM_FILE_UNENDED")) memset(field + strlen(field), '/', kAneCreateArgsText - strlen(field));
        }
        if (!strcmp(kase, "id-in-path")) {      // a load from the daemon's cache: no identifier text, the program path names both folders
            char path[300];
            snprintf(path, sizeof path, "/cache/27X1/ModelAssetsCache/client/%.64s/%.64s/model.hwx", c->model, c->model + 65);
            memcpy(c->args + kAneCreateArgsModelPath, path, strlen(path));
        } else if (strcmp(kase, "no-id")) memcpy(c->args + kAneCreateArgsCacheId, c->model, strlen(c->model));
        if (getenv("ANECORE_SIM_IDENTITY")) {
            snprintf((char *)c->args + kAneCreateArgsIdentity, kAneCreateArgsIdentityText, "%s", getenv("ANECORE_SIM_IDENTITY"));
            u32(c->args + kAneCreateArgsClientPid, (uint32_t)getpid());
        }
        c->id = submit(s, regular(kAneRegCreate, dir, sizeof dir, 0));
        if (!strcmp(kase, "cancel-create")) {
            ah_cancelled(g_core, c->id);
            printf("cancelled completes=%d pending=%d\n", answer(s, c->id)->completes, ah_pending(g_core));
            pause_for(3000);
            printf("later completes=%d output=%s\n", answer(s, c->id)->completes, g64(c->out + kAneCreateOutHandle) ? "written" : "untouched");
        }
        if (!burst) finish(s, c->id);
        if (getenv("ANECORE_SIM_FORGET") && g64(c->out + kAneCreateOutHandle)) {
            printf("destroy status=0x%x\n", call(s, regular(kAneRegDestroy, c->out, 0x10, 0))->status);
            memset(c->out + kAneCreateOutHandle, 0, 8);
        }
    }
    for (int k = 0, open = clients; open; k = (k + 1) % clients) {       // answers in the order they come
        Client *c = &s->client[k];
        Answer *a = c->id ? answer(s, c->id) : NULL;
        if (a && a->completes) {
            c->id = 0; open--;
            c->handle = g64(c->out + kAneCreateOutHandle); c->n_in = g32(c->out + kAneCreateOutInputs); c->n_out = g32(c->out + kAneCreateOutOutputs); c->n_proc = g32(c->out + kAneCreateOutProcedures);
            if (a->status) c->handle = 0;
            served += c->handle != 0;
            if (burst) printf("client %d model %d answered after %.0f ms\n", k, k % models, (aw_now() - begun) * 1e3);
            printf("create status=0x%x handle=%s inputs=%u outputs=%u completes=%d extended=%d\n", a->status, c->handle ? "set" : "0", c->n_in, c->n_out, a->completes, a->extended);
        } else if (k == clients - 1) {
            int waiting = 0, told = 0;
            for (int i = 0; i < clients; i++) if (s->client[i].id && !answer(s, s->client[i].id)->completes) { waiting++; told += answer(s, s->client[i].id)->extended > 0; }
            if (waiting && slow_files(0) == waiting && told == waiting) { printf("sim: %d answered while %d wait for a file\n", clients - waiting, waiting); slow_files(1); }
            turn(1);
            if (aw_now() - begun > kPatience) { fprintf(stderr, "sim: a create has no answer\n"); give_up(); }
        }
    }

    // ---- every program as its client sees it
    const int share = env_int("ANECORE_SIM_SHARE", 0), answered = !strncmp(kase, "events-answered", 15), no_wait = !strncmp(kase, "no-wait", 7) || answered;
    for (; clients < share && clients < kMaxClients; clients++) { s->client[clients] = s->client[0]; served++; }
    for (int k = 0; k < clients; k++) { s->client[k].procedure = share ? k : env_int("ANECORE_SIM_PROCEDURE", 0); s->client[k].surf_proc = env_int("ANECORE_SIM_SURF_PROCEDURE", s->client[k].procedure); }
    const uint64_t cb_fn = 0x1b2587554ull, cb_ref = 0x600001234560ull;
    float *values[64] = {0};
    for (int k = 0; k < clients; k++) {
        Client *c = &s->client[k];
        if (!c->handle) continue;
        const uint64_t place = (uint64_t)k * kEach;
        char entry[1600], err[200] = "", source[1100];
        ASRights rights = as_rights_of(0);
        ACNetwork network;
        // The tensors' layout, the way a client learns it from the compiled program: here from the store's entry, or from
        // the compiled file of a program compiled ahead of time.
        const AGOpeners openers = {.weights = as_open_weights, .model = as_open_model, .ctx = &rights};
        snprintf(entry, sizeof entry, "%s/%s", argv[2], c->model);
        const int bad = getenv("ANECORE_SIM_FILE") ? ap_read_compiled(getenv("ANECORE_SIM_FILE"), &openers, &c->ports, source, sizeof source, err, sizeof err) :
                        ap_read(entry, &openers, &c->ports, err, sizeof err) || as_resolve(&cfg, c->model, NULL, entry, sizeof entry, source, sizeof source, err, sizeof err);
        if (bad || ac_prepare(&cfg, source, &rights, &c->ports, &network, err, sizeof err) || !network.proven) { fprintf(stderr, "sim: %s\n", err); return 1; }
        ac_release(&network);
        // The daemon's own open of the device, then the status read the library makes when the reply says "regular".
        uint8_t reg_open[kAneOpenBytes] = {0};
        memset(reg_open + 0x18, 0xff, 4);
        Answer *a = call(s, regular(kAneRegOpen, reg_open, sizeof reg_open, kAneOpenBytes));
        printf("regular open status=0x%x state=%u\n", a->status, a->reply[kAneOpenReplyRegularState]);
        a = call(s, regular(kAneRegStatus, NULL, 0, kAneStatusBytes));
        printf("status status=0x%x reply=%u\n", a->status, a->len);
        // Populate: the library's size rule and pointer setup.
        const uint64_t need = (uint64_t)(c->n_in + c->n_out) * kAneTensorBytes + (uint64_t)c->n_proc * kAneProcBytes;
        uint8_t dir[kAneDirBytes] = {0}, prep[kAnePrepareBytes] = {0}, open_in[kAneOpenBytes] = {0};
        u64(dir + kAneDirArgsAddr, kArgsAddr + place); u64(dir + kAneDirArgsLen, sizeof c->args); u64(dir + kAneDirOutAddr, kOutAddr + place); u64(dir + kAneDirOutLen, sizeof c->out);
        c->buf_len = !strcmp(kase, "populate-short") ? need - 1 : need;
        c->buf = calloc(1, (size_t)c->buf_len);
        u64(c->out + kAneCreateOutBuffer, kBufAddr + place); u64(c->out + kAneCreateOutBufferBytes, c->buf_len);
        c->out_read = 0;
        a = call(s, regular(kAneRegPopulate, dir, sizeof dir, 0));
        printf("populate status=0x%x procedures=%u bytes=%llu\n", a->status, c->n_proc, (unsigned long long)need);
        if (!a->status) {
            const uint8_t *in_names = c->buf + (size_t)c->n_in * kAneTensorNames, *outs = c->buf + (size_t)c->n_in * kAneTensorBytes;
            const uint8_t *out_names = outs + (size_t)c->n_out * kAneTensorNames, *proc = outs + (size_t)c->n_out * kAneTensorBytes;
            for (uint32_t i = 0; i < c->n_in; i++) printf("described input %u name=%s bytes=%u\n", i, (const char *)in_names + (size_t)i * kAneNameBytes, g32(c->buf + 4 * i));
            for (uint32_t i = 0; i < c->n_out; i++) printf("described output %u name=%s bytes=%u\n", i, (const char *)out_names + (size_t)i * kAneNameBytes, g32(outs + 4 * i));
            for (uint32_t i = 0; i < c->n_proc; i++, proc += kAneProcBytes) {
                const uint32_t co = g32(proc + kAneProcOutputCount);
                printf("described procedure name=%s id=%u inputs=%u outputs=%u last_output_index=%u\n", (const char *)proc, g32(proc + kAneProcId), g32(proc + kAneProcInputCount), co, g32(proc + kAneProcOutputs + 4 * (co ? co - 1 : 0)));
            }
        }
        u64(prep + kAnePrepareHandle, !strcmp(kase, "prepare-bad-handle") ? c->handle + 55 : c->handle);
        memset(prep + kAnePrepareReplyBuffer, 0xee, 8);
        a = call(s, regular(kAneRegPrepare, prep, sizeof prep, sizeof prep));
        printf("prepare status=0x%x reply=%u buffer_handle=%llu\n", a->status, a->len, a->len == sizeof prep ? (unsigned long long)g64(a->reply + kAnePrepareReplyBuffer) : 1ull);
        if (!strcmp(kase, "destroy")) printf("destroy status=0x%x\n", call(s, regular(kAneRegDestroy, c->out, 0x10, 0))->status);
        const uint64_t open_handle = !strcmp(kase, "bad-handle") ? c->handle + 77 : c->handle;
        u64(open_in + kAneOpenHandle, open_handle);
        open_in[kAneOpenReplyRegularState] = 7;           // whatever the application sent there, the reply says 0
        if (strcmp(kase, "no-wait-no-target") && strcmp(kase, "events-answered-no-target")) { u64(open_in + kAneOpenCallback, cb_fn); u64(open_in + kAneOpenRefcon, cb_ref); }
        a = call(s, (AHRequest){.client_id = 2 + (uint64_t)k, .pid = 200 + k, .process = "app", .path = kAnePathDirect, .selector = kAneDirOpen, .struct_in = sizeof open_in, .struct_out = kAneOpenBytes, .inl = open_in});
        printf("open status=0x%x reply=%u\n", a->status, a->len);
        if (a->len == kAneOpenBytes) printf("direct open state=%u\n", a->reply[kAneOpenReplyRegularState]);

        // Its surfaces ahead of the request, and taken back.
        uint8_t ahead[kAneMapBytes];
        memset(ahead, 0xee, sizeof ahead);
        u64(ahead + kAneMapHandle, open_handle); u32(ahead + kAneMapCount, !strcmp(kase, "map-many") ? kAneMapMaxSurfaces + 1 : 3);
        AHRequest ask = {.client_id = 2 + (uint64_t)k, .pid = 200 + k, .process = "app", .path = kAnePathDirect, .selector = kAneDirMap, .struct_in = sizeof ahead, .struct_out = sizeof ahead, .inl = ahead};
        a = call(s, ask);
        int addresses = 0;
        for (int i = 0; a->len == sizeof ahead && i < kAneMapMaxSurfaces; i++) addresses += g64(a->reply + i * kAneMapEntryBytes + kAneMapEntryAddress) != 0;
        printf("map status=0x%x reply=%u addresses=%d\n", a->status, a->len, addresses);
        ask.selector = kAneDirUnmap; ask.struct_out = 0;
        a = call(s, ask);
        printf("unmap status=0x%x reply=%u\n", a->status, a->len);

        // Its request, with surfaces of its own (sized by surf_proc's tensors).
        const int procedure = c->procedure, surf_proc = c->surf_proc;
        if (procedure >= c->ports.n_proc || surf_proc >= c->ports.n_proc) { fprintf(stderr, "sim: no procedure %d\n", procedure); return 1; }
        const APProcedure *q = &c->ports.proc[procedure], *sp = &c->ports.proc[surf_proc];
        const int outputs = !strcmp(kase, "subset") ? 1 : q->n_out;
        for (int i = 0; i < procedure; i++) { c->base_in += c->ports.proc[i].n_in; c->base_out += c->ports.proc[i].n_out; }
        c->req = calloc(1, kAneReqBytes);
        c->first_surf = s->n_surf;
        u64(c->req + kAneReqHandle, open_handle);
        if (answered) u64(c->req + kAneReqEvents, kEventsAddr);
        u32(c->req + kAneReqInputCount, (uint32_t)q->n_in); u32(c->req + kAneReqOutputCount, (uint32_t)outputs); u32(c->req + kAneReqProcedure, (uint32_t)procedure);
        if (sp->n_in != q->n_in || sp->n_out < outputs) { fprintf(stderr, "sim: procedure %d has other tensors than %d\n", surf_proc, procedure); return 1; }
        for (int i = 0; i < q->n_in + outputs; i++) {
            const APPort *p = &sp->port[i];
            const int side = i >= q->n_in, si = s->n_surf++;
            uint64_t bytes = ap_span(p);
            if ((!strcmp(kase, "short-surface") || !strcmp(kase, "events-answered-fail")) && i == q->n_in + outputs - 1) bytes -= 1;
            if (si >= kMaxSurf) return 1;
            s->surf[si].id = 0x190 + (uint32_t)si; s->surf[si].len = bytes; s->surf[si].bytes = malloc(bytes);
            memset(s->surf[si].bytes, 0xee, bytes);
            if (!side && i < 64 && !values[i]) {
                size_t count = ap_count(p);                         // with ANECORE_SIM_SHARE: enough for any of the procedures
                for (int j = 0; share && j < c->ports.n_proc; j++) if (i < c->ports.proc[j].n_in && ap_count(&c->ports.proc[j].port[i]) > count) count = ap_count(&c->ports.proc[j].port[i]);
                values[i] = calloc(count, sizeof(float));
                // An input that was named has to be there in full: a silent zero input would make every later comparison void.
                if (6 + i < argc) {
                    FILE *f = fopen(argv[6 + i], "rb");
                    if (!f || fread(values[i], sizeof(float), count, f) != count) { fprintf(stderr, "sim: input %d (%s) missing or short\n", i, argv[6 + i]); return 1; }
                    fclose(f);
                }
            }
            uint32_t sym = (uint32_t)(side ? c->base_out + i - q->n_in : c->base_in + i);
            if (!strcmp(kase, "dup-symbol") && side && i == q->n_in + 1) sym--;
            if (!strcmp(kase, "sym-range") && side && i == q->n_in) sym = 4000;
            u32(c->req + kAneReqSurfaceIds + 4 * i, s->surf[si].id);
            u32(c->req + kAneReqSymbolIndices + 4 * i, sym);
        }
    }

    // ---- requests
    const int recover = env_int("ANECORE_SIM_RECOVER", rounds);
    char victim[24] = "", sleeper[24] = "";
    int asleep_at = -1;
    if (getenv("ANECORE_SIM_ASLEEP")) sscanf(getenv("ANECORE_SIM_ASLEEP"), "%20[^:]:%d", sleeper, &asleep_at);
    int kill_at = -1;
    if (getenv("ANECORE_SIM_KILL_CHILD")) sscanf(getenv("ANECORE_SIM_KILL_CHILD"), "%20[^:]:%d", victim, &kill_at);
    int away_at[4] = {-1, -1, -1, -1}, away_ms[4] = {0}, n_away = 0;
    for (const char *a = getenv("ANECORE_SIM_IDLE"); a && n_away < 4 && sscanf(a, "%d:%d", &away_at[n_away], &away_ms[n_away]) == 2; a = strchr(a, ',') ? strchr(a, ',') + 1 : NULL) n_away++;
    double fastest = 1e9, slowest = 0;
    uint32_t last_status = 1;
    int asked = 0, turn_of = 0;
    for (int round = 0; served && round < rounds; round++) {
        if (round) pause_for(0);
        for (int i = 0; i < n_away; i++) if (round == away_at[i]) idle(away_ms[i] / 1e3);
        for (const double end = aw_now() + kPatience; round >= recover && (ah_dsp_outlook(g_core) == 0 || ah_dsp_outlook(g_core) == -1) && aw_now() < end;) turn(0.05);
        if (round == kill_at) kill_child(victim);
        const pid_t still = round == asleep_at ? stand_still(sleeper) : 0;
        int first = 0, last = clients - 1;
        if (!burst) { while (!s->client[turn_of % clients].handle) turn_of++; first = last = turn_of++ % clients; }
        double t0[kMaxClients];
        for (int k = first; k <= last; k++) {
            Client *c = &s->client[k];
            if (!c->handle) continue;
            const APProcedure *q = &c->ports.proc[c->procedure], *sp = &c->ports.proc[c->surf_proc];
            const int outputs = (int)g32(c->req + kAneReqOutputCount);
            for (int i = 0; i < q->n_in + outputs; i++) {
                if (i < q->n_in) fill_input(s->surf[c->first_surf + i].bytes, &sp->port[i], values[i], 1 + (float)round / 8);
                else memset(s->surf[c->first_surf + i].bytes, 0xee, s->surf[c->first_surf + i].len);
            }
            u64(c->req + kAneReqTransaction, (uint64_t)round * 100 + (uint64_t)k);
            t0[k] = aw_now();
            c->id = submit(s, (AHRequest){.client_id = 2 + (uint64_t)k, .pid = 200 + k, .process = "app", .path = kAnePathDirect, .selector = kAneDirRequest,
                                          .scalar_in_count = 1, .scalar_in = {no_wait ? 0 : 1}, .struct_in = kAneReqBytes, .struct_out = kAneReqReplyBytes, .inl = c->req,
                                          .answered = answered});
            asked++;
            if (!strcmp(kase, "cancel") && !round) {
                if (getenv("ANECORE_SIM_CANCEL_AT")) until_gone(getenv("ANECORE_SIM_CANCEL_AT"));
                ah_cancelled(g_core, c->id);
                int mapped = 0, dirty = 0;
                for (int i = 0; i < s->n_surf; i++) mapped += s->surf[i].mapped;
                pause_for(1000);
                for (int i = q->n_in; i < q->n_in + outputs; i++) for (uint64_t b = 0; b < s->surf[c->first_surf + i].len; b++) dirty += s->surf[c->first_surf + i].bytes[b] != 0xee;
                printf("cancelled completes=%d still_mapped=%d bytes_written=%d pending=%d\n", answer(s, c->id)->completes, mapped, dirty, ah_pending(g_core));
            }
        }
        if (round == asleep_at) sleep_and_wake(sleeper, still);
        if (getenv("ANECORE_SIM_LEAVE")) {
            const int want = env_int("ANECORE_SIM_LEAVE", 1);
            for (const double end = aw_now() + kPatience; state("cpu", " at_work=") < want && aw_now() < end;) turn(0.05);
            printf("leaves with at_work=%d\n", state("cpu", " at_work="));
            ah_destroy(g_core);
            for (int k = first; k <= last; k++) if (s->client[k].handle) printf("left with status=0x%x completes=%d\n", answer(s, s->client[k].id)->status, answer(s, s->client[k].id)->completes);
            printf("left descriptors=%d shared_mappings=%d children=%d\n", open_descriptors() - descriptors, shared_mappings() - mappings, waitpid(-1, NULL, WNOHANG) >= 0 || errno != ECHILD);
            return 0;
        }
        for (int k = first; k <= last; k++) {
            Client *c = &s->client[k];
            if (!c->handle) continue;
            const Answer *a = finish(s, c->id);
            const APProcedure *q = &c->ports.proc[c->procedure];
            const double took = (aw_now() - t0[k]) * 1e3;
            const uint64_t txn = g64(c->req + kAneReqTransaction), handle = g64(c->req + kAneReqHandle);
            if (took < fastest) fastest = took;
            if (took > slowest) slowest = took;
            uint64_t sum = 0xcbf29ce484222325ull;
            for (int i = q->n_in; i < q->n_in + (int)g32(c->req + kAneReqOutputCount); i++) for (uint64_t b = 0; b < s->surf[c->first_surf + i].len; b++) sum = (sum ^ s->surf[c->first_surf + i].bytes[b]) * 0x100000001b3ull;
            if (report) printf("round=%d client=%d status=0x%x outputs=%016llx\ntook round=%d ms=%.2f\n", round, k, a->status, (unsigned long long)sum, round, took);
            last_status = a->status;
            if (no_wait) printf("request status=0x%x reply=%u completes=%d message=%d target=%d transaction=%d handle=%d state=%llu event=%llu result=0x%x list_reads=%d\n", a->status, a->len, a->completes,
                                a->messages, a->callback == cb_fn && a->refcon == cb_ref, (a->args[kAneAsyncTransactionLow] | a->args[kAneAsyncTransactionHigh] << 32) == txn,
                                (a->args[kAneAsyncHandleLow] | a->args[kAneAsyncHandleHigh] << 32) == handle, (unsigned long long)a->args[kAneAsyncState], (unsigned long long)a->args[kAneAsyncEvent],
                                a->result, s->list_reads);
            if (answered) printf("failure message set=%d result=0x%x target=%d transaction=%d handle=%d state=%llu\n", a->aborts, a->abort_result, a->abort_callback == cb_fn && a->abort_refcon == cb_ref,
                                 (a->abort_args[kAneAsyncTransactionLow] | a->abort_args[kAneAsyncTransactionHigh] << 32) == txn,
                                 (a->abort_args[kAneAsyncHandleLow] | a->abort_args[kAneAsyncHandleHigh] << 32) == handle, (unsigned long long)a->abort_args[kAneAsyncState]);
            else printf("request status=0x%x reply=%u completes=%d echo=%d state=%u extended=%d\n", a->status, a->len, a->completes, a->len >= 16 && g64(a->reply) == txn && g64(a->reply + 8) == handle,
                        a->len >= 0x40 ? g32(a->reply + kAneReqReplyState) : 0, a->extended);
        }
    }
    for (int i = 0; i < n_away; i++) if (away_at[i] == rounds) idle(away_ms[i] / 1e3);
    int still_mapped = 0, untouched = 0, outputs = 0;
    for (int i = 0; i < s->n_surf; i++) still_mapped += s->surf[i].mapped;
    for (int k = 0; k < clients; k++) {
        const Client *c = &s->client[k];
        if (!c->handle) continue;
        const APProcedure *q = &c->ports.proc[c->procedure];
        for (int i = q->n_in; i < q->n_in + (int)g32(c->req + kAneReqOutputCount); i++, outputs++) {
            const int si = c->first_surf + i;
            uint64_t b = 0;
            while (b < s->surf[si].len && s->surf[si].bytes[b] == 0xee) b++;
            untouched += b == s->surf[si].len;
            if (last_status || b == s->surf[si].len) continue;
            char path[1700], plain[600];
            snprintf(plain, sizeof plain, "%s", q->port[i].name);
            for (char *p = plain; *p; p++) if (*p == '/') *p = '_';
            char *mark = strstr(plain, "@output");
            if (mark) *mark = 0;
            if (clients > 1) snprintf(path, sizeof path, "%s/%d-%s.f32", outdir, k, plain); else snprintf(path, sizeof path, "%s/%s.f32", outdir, plain);
            write_output(path, &q->port[i], s->surf[si].bytes);
        }
    }
    if (served) printf("surfaces still_mapped=%d outputs_untouched=%d of %d\n", still_mapped, untouched, outputs);
    if (getenv("ANECORE_SIM_FORGET"))
        for (const double end = aw_now() + kPatience; (state("files", " busy=") > 0 || state("files", " waiting=") > 0) && aw_now() < end;) turn(0.05);
    if (getenv("ANECORE_SIM_AGAIN")) {
        Client *c = &s->client[0];
        uint8_t dir[kAneDirBytes] = {0};
        printf("destroy status=0x%x\n", call(s, regular(kAneRegDestroy, c->out, 0x10, 0))->status);
        u64(dir + kAneDirArgsAddr, kArgsAddr); u64(dir + kAneDirArgsLen, sizeof c->args); u64(dir + kAneDirOutAddr, kOutAddr); u64(dir + kAneDirOutLen, sizeof c->out);
        printf("create status=0x%x again\n", call(s, regular(kAneRegCreate, dir, sizeof dir, 0))->status);
        uint8_t prep[kAnePrepareBytes] = {0};
        memcpy(prep + kAnePrepareHandle, c->out + kAneCreateOutHandle, 8);
        call(s, regular(kAneRegPrepare, prep, sizeof prep, sizeof prep));
        until(getenv("ANECORE_SIM_AGAIN"));
    }
    ah_write_routes(g_core, stdout);
    if (report && asked) printf("rounds fastest_ms=%.3f slowest_ms=%.3f\n", fastest, slowest);
    for (int i = 0; i < 64; i++) free(values[i]);
    for (int i = 0; i < s->n_surf; i++) free(s->surf[i].bytes);
    for (int k = 0; k < clients; k++) { Client *c = &s->client[k]; if (c->handle) ap_free(&c->ports); free(c->buf); free(c->req); }
    if (getenv("ANECORE_SIM_TAKE_NAMES")) take_names(0);
    if (getenv("ANECORE_SIM_STUCK")) {
        pid_t pids[8];
        const int n = proc_listchildpids(getpid(), pids, sizeof pids);
        for (int i = 0; i < n && i < 8; i++) kill(pids[i], SIGSTOP);
        printf("sim: stuck children=%d\n", n);
    }
    const double leaving = aw_now();
    ah_destroy(g_core); free(s); free(ids);
    printf("shutdown_ms=%.0f\n", (aw_now() - leaving) * 1e3);
    printf("left descriptors=%d shared_mappings=%d children=%d\n", open_descriptors() - descriptors, shared_mappings() - mappings, waitpid(-1, NULL, WNOHANG) >= 0 || errno != ECHILD);
    return 0;
}
