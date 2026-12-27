// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "aneworker.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <mach/mach.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

enum { kLeaveSeconds = 3, kBadStarts = 3 };    // for a child to finish in order once the socket is closed; starts without success before waiting calls end

typedef struct { void *base; size_t bytes; } Region;

// resting: no child until a call comes (on demand); idle: the child ended after idle_s without a call.
enum { kOff, kDown, kResting, kIdle, kStarting, kUp };
static const char *const kStateName[] = {"off", "down", "resting", "idle", "starting", "up"};

struct AWorker {
    AWConfig cfg;
    char name[24], child[1024], arg[kAWMaxArgs][1024];
    FILE *log;
    int state, fd;                             // fd: the socket, -1 without a child
    pid_t pid;                                 // the child, until it is reaped
    double started, kill_at;                   // by aw_awake; kill_at: when a child that was told to leave has had its time
    double retry_at, delay;
    double active;                             // the last call taken or ended, or the child's start
    int wanted;                                // idle or down: a call came that starts the child again (wake)
    double idle_call;                          // the last call that found the child idle (0: none)
    unsigned idle_calls, idle_now;             // calls that found it idle and did not start it: in all, since this idle end
    int said_down;                             // the present trouble is in the log
    int bad_starts;                            // in a row
    char because[200];
    unsigned starts, lost, built, runs, good_runs;
    uint64_t order, held;                      // held: memory of all programs, as the child last said
    AWMessage in;                              // the message being received
    size_t in_got;
    AWProgram *slot[kAWSlots];                 // programs the child holds or builds
    AWProgram *all;
    AWCall *ended, **ended_last;               // results that wait for their done()
};

enum { kNotBuilt, kBuilding, kBuilt, kRunning };
struct AWProgram {
    AWorker *w;
    AWProgram *next;
    AWSpec spec;
    AWHold *hold;
    int state, slot;                           // slot: -1 when not in the child
    int refused;                               // the child will never take it
    double last_use, retry_at, since, limit;   // since (by aw_awake), limit: of the work at hand
    Region job, in, out;
    size_t out_bytes;
    int out_sent;
    uint64_t bytes;                            // also after a release: what it will need again
    int device_nodes, nodes;
    char because[200];
    AWCall *first, **last;                     // waiting; while at work the first one is being served
};

static double seconds(clockid_t clock) { struct timespec ts; clock_gettime(clock, &ts); return (double)ts.tv_sec + ts.tv_nsec * 1e-9; }
double aw_now(void) { return seconds(CLOCK_MONOTONIC); }
double aw_awake(void) { return seconds(CLOCK_UPTIME_RAW); }
static void nap_ms(long ms) { nanosleep(&(struct timespec){0, ms * 1000000}, NULL); }
static int at_work(const AWProgram *p) { return p->state == kBuilding || p->state == kRunning; }

static void say(AWorker *w, const char *fmt, ...)
{
    if (!w->log) return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(w->log, "%s ", w->name);
    vfprintf(w->log, fmt, ap);
    va_end(ap);
    fputc('\n', w->log);
    fflush(w->log);
}

// ---- shared memory: anonymous after the call, gone with the last mapping

// The name exists for a moment only, but every process shares these names: one that could be foreseen could be taken.
static int region_make(size_t bytes, Region *r)
{
    enum { kTries = 8 };
    char name[31];
    uint32_t any[3];
    int fd = -1;
    const size_t page = (size_t)getpagesize();
    bytes = (bytes + page) & ~(page - 1);                        // never empty
    for (int i = 0; fd < 0 && i < kTries && (!i || errno == EEXIST); i++) {
        arc4random_buf(any, sizeof any);
        snprintf(name, sizeof name, "/pane.%08" PRIx32 "%08" PRIx32 "%08" PRIx32, any[0], any[1], any[2]);
        fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    }
    if (fd < 0) return -1;
    shm_unlink(name);
    void *base = ftruncate(fd, (off_t)bytes) ? MAP_FAILED : mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (base == MAP_FAILED) { const int e = errno; close(fd); errno = e; return -1; }
    *r = (Region){base, bytes};
    return fd;
}

static void region_free(Region *r)
{
    if (r->base) munmap(r->base, r->bytes);
    *r = (Region){NULL, 0};
}

// ---- messages

static int send_message(AWorker *w, const AWMessage *m, const int *fds, int n_fds)
{
    char control[CMSG_SPACE(kAWMaxFds * sizeof(int))] = {0};
    struct iovec iov = {(void *)(uintptr_t)m, sizeof *m};
    struct msghdr h = {.msg_iov = &iov, .msg_iovlen = 1};
    if (n_fds) {
        h.msg_control = control; h.msg_controllen = (socklen_t)CMSG_SPACE((size_t)n_fds * sizeof(int));
        struct cmsghdr *c = CMSG_FIRSTHDR(&h);
        c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = (socklen_t)CMSG_LEN((size_t)n_fds * sizeof(int));
        memcpy(CMSG_DATA(c), fds, (size_t)n_fds * sizeof(int));
    }
    ssize_t n;
    while ((n = sendmsg(w->fd, &h, 0)) < 0 && errno == EINTR) {}
    return n == (ssize_t)sizeof *m ? 0 : -1;                     // there is room for one message per slot (SO_SNDBUF)
}

// 1: a message is in w->in. 0: not yet. -1: the child is gone.
static int receive_message(AWorker *w)
{
    for (;;) {
        const ssize_t n = recv(w->fd, (char *)&w->in + w->in_got, sizeof w->in - w->in_got, MSG_DONTWAIT);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
        if (n <= 0) return -1;
        if ((w->in_got += (size_t)n) < sizeof w->in) continue;
        w->in_got = 0;
        w->in.text[sizeof w->in.text - 1] = 0;
        return 1;
    }
}

// ---- calls

// The first call of a program has its result; done() comes from aw_poll, when nothing here is half way.
static void end_call(AWProgram *p, int result, const char *why)
{
    AWCall *c = p->first;
    if (!c) return;
    if (!(p->first = c->next)) p->last = &p->first;
    c->next = NULL; c->result = result;
    snprintf(c->why, sizeof c->why, "%s", why ? why : "");
    *p->w->ended_last = c; p->w->ended_last = &c->next;
}

static void end_all_calls(AWProgram *p, int result, const char *why) { while (p->first) end_call(p, result, why); }

// ---- the child

// The program is no longer in the child. The next build gets new memory: a dying child may still write into the old one.
static void forget(AWProgram *p)
{
    AWorker *w = p->w;
    if (p->slot >= 0) {
        w->slot[p->slot] = NULL; p->slot = -1;
        w->held -= p->bytes < w->held ? p->bytes : w->held;
    }
    p->state = kNotBuilt; p->out_sent = 0;
    region_free(&p->job); region_free(&p->in); region_free(&p->out);
}

static int reap(AWorker *w, char *how, size_t n)
{
    int st;
    if (w->pid <= 0) return 1;
    const pid_t r = waitpid(w->pid, &st, WNOHANG);
    if (!r || (r < 0 && errno == EINTR)) return 0;
    if (how && r > 0) snprintf(how, n, WIFSIGNALED(st) ? " (signal %d)" : " (exit %d)", WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st));
    w->pid = 0;
    return 1;
}

// Wait for the child's end until aw_awake() is end: a short sleep can last much longer than asked for.
static int reap_until(AWorker *w, double end, char *how, size_t n)
{
    while (!reap(w, how, n)) {
        if (aw_awake() >= end) return 0;
        nap_ms(2);
    }
    return 1;
}

static void hold_program(AWProgram *p, double now)
{
    if (!p->hold) return;
    double hold = p->w->cfg.hold_s;
    for (int i = 0; i < p->hold->failures && i < 4; i++) hold *= 10;
    p->hold->failures++;
    p->hold->until = now + (hold > 86400 ? 86400 : hold);
}

// The child is no longer to be trusted, whatever the reason. What was at work in it has failed; what was waiting goes on
// waiting for the next child if its worker is patient and children do start. hung: the child does not answer; it is killed. Else the closed
// socket tells it to leave, with some time to do so in order (aw_poll ends the wait). At most 20 ms go into learning how
// a child ended.
static void lose(AWorker *w, const char *why, int hung)
{
    char how[40] = "", text[200];
    const double now = aw_now();
    if (w->fd >= 0) { close(w->fd); w->fd = -1; }
    if (hung && w->pid > 0) kill(w->pid, SIGKILL);
    reap_until(w, aw_awake() + 0.02, how, sizeof how);
    w->kill_at = aw_awake() + kLeaveSeconds;
    if (w->state == kUp) w->lost++; else w->bad_starts++;
    snprintf(text, sizeof text, "%.150s%s", why, how);
    for (AWProgram *p = w->all; p; p = p->next) {
        if (at_work(p)) { hold_program(p, now); end_call(p, kAWLost, text); }
        forget(p);
        if (!w->cfg.patient || w->bad_starts >= kBadStarts) end_all_calls(p, kAWLost, text);
    }
    w->held = 0; w->in_got = 0;
    w->state = kDown;
    w->delay = w->delay > 0 && w->good_runs < (unsigned)w->cfg.forget ? w->delay * 2 : w->cfg.retry_s;
    if (w->delay > w->cfg.retry_max_s) w->delay = w->cfg.retry_max_s;
    w->good_runs = 0;
    w->retry_at = now + w->delay;
    memcpy(w->because, text, sizeof w->because);
    if (!w->said_down) say(w, "down: %s; the first call after %.1f s starts it again", w->because, w->delay);
    w->said_down = 1;
}

static void start(AWorker *w)
{
    int pair[2] = {-1, -1}, high = -1, rc, n = 1;
    const int one = 1, room = 1 << 16;
    const struct timeval second = {1, 0};
    char *argv[kAWMaxArgs + 2] = {w->child};
    posix_spawn_file_actions_t files;
    posix_spawnattr_t attr;
    sigset_t all, none;
    for (int i = 0; i < kAWMaxArgs && w->cfg.args[i]; i++) argv[n++] = w->arg[i];
    w->starts++;
    w->started = aw_awake(); w->active = aw_now();
    w->state = kStarting; w->wanted = 0;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) || (high = fcntl(pair[1], F_DUPFD_CLOEXEC, 16)) < 0) { rc = errno; goto out; }
    fcntl(pair[0], F_SETFD, FD_CLOEXEC);
    setsockopt(pair[0], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    setsockopt(pair[0], SOL_SOCKET, SO_SNDBUF, &room, sizeof room);
    setsockopt(pair[0], SOL_SOCKET, SO_SNDTIMEO, &second, sizeof second);
    posix_spawn_file_actions_init(&files);
    posix_spawnattr_init(&attr);
    sigfillset(&all); sigemptyset(&none);
    posix_spawnattr_setsigdefault(&attr, &all);
    posix_spawnattr_setsigmask(&attr, &none);
    posix_spawnattr_setpgroup(&attr, 0);
    if (w->cfg.confined) posix_spawnattr_setspecialport_np(&attr, MACH_PORT_NULL, TASK_BOOTSTRAP_PORT);
    // Only these four descriptors: the helper's kernel connection and files stay its own.
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_CLOEXEC_DEFAULT);
    posix_spawn_file_actions_addopen(&files, 0, "/dev/null", O_RDONLY, 0);
    if (w->log && fileno(w->log) >= 0) {
        fflush(w->log);
        const int out = fileno(w->log);
        posix_spawn_file_actions_adddup2(&files, out, out == 1 ? 1 : 2);
        posix_spawn_file_actions_adddup2(&files, out == 1 ? 1 : 2, out == 1 ? 2 : 1);
    }
    posix_spawn_file_actions_adddup2(&files, high, kAWSocket);
    rc = posix_spawn(&w->pid, w->child, &files, &attr, argv, w->cfg.env ? (char *const *)(uintptr_t)w->cfg.env : environ);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&files);
out:
    if (high >= 0) close(high);
    if (pair[1] >= 0) close(pair[1]);
    if (!rc) { w->fd = pair[0]; return; }
    if (pair[0] >= 0) close(pair[0]);
    w->pid = 0;
    char why[80];
    snprintf(why, sizeof why, "the child did not start: %s", strerror(rc));
    lose(w, why, 0);
}

static void drop(AWProgram *p)
{
    AWorker *w = p->w;
    const AWMessage m = {.kind = kAWDrop, .slot = (uint32_t)p->slot};
    if (p->slot >= 0 && send_message(w, &m, NULL, 0)) { lose(w, "the child does not read", 1); return; }
    forget(p);
}

// Give up the program that was not used for the longest time; if all have calls, the one whose turn comes last. 0: every
// program is at work.
static int drop_oldest(AWorker *w)
{
    AWProgram *old = NULL;
    for (int i = 0; i < kAWSlots; i++) {
        AWProgram *p = w->slot[i];
        if (!p || at_work(p)) continue;
        if (!old || (!p->first && old->first) || (!p->first == !old->first && (p->first ? p->first->order > old->first->order : p->last_use < old->last_use))) old = p;
    }
    if (old) drop(old);
    return old != NULL;
}

static int programs_in(const AWorker *w) { int n = 0; for (int i = 0; i < kAWSlots; i++) n += w->slot[i] != NULL; return n; }
static int busy(const AWorker *w) { int n = 0; for (const AWProgram *p = w->all; p; p = p->next) n += at_work(p); return n; }

static void send_build(AWProgram *p)
{
    AWorker *w = p->w;
    const uint64_t expect = p->bytes ? p->bytes : p->spec.job_bytes;
    int fds[kAWMaxFds] = {-1, -1}, at = -1;
    while (w->state == kUp && (programs_in(w) >= w->cfg.max_programs || w->held + expect > w->cfg.budget) && drop_oldest(w)) {}
    if (w->state != kUp) return;
    for (int i = 0; i < kAWSlots && at < 0; i++) if (!w->slot[i]) at = i;
    if (at < 0) return;                                               // not with fewer lanes than programs
    if ((fds[0] = region_make(p->spec.job_bytes, &p->job)) < 0 || (fds[1] = region_make(p->spec.in_bytes, &p->in)) < 0) {
        snprintf(p->because, sizeof p->because, "shared memory: %s", strerror(errno));
        p->retry_at = aw_now() + w->cfg.hold_s;
        end_all_calls(p, kAWNoMemory, p->because);
        forget(p);
    } else {
        p->spec.write_job(p->spec.ctx, p->job.base);
        p->slot = at; w->slot[at] = p; p->state = kBuilding; p->since = aw_awake(); p->limit = p->spec.build_limit_s;
        p->bytes = 0;
        const AWMessage m = {.kind = kAWBuild, .slot = (uint32_t)at, .job_bytes = p->job.bytes, .in_bytes = p->in.bytes, .out_bytes = p->spec.out_bytes};
        if (send_message(w, &m, fds, 2)) lose(w, "the child does not read", 1);
    }
    for (int i = 0; i < 2; i++) if (fds[i] >= 0) close(fds[i]);
}

static void send_run(AWProgram *p)
{
    AWorker *w = p->w;
    AWMessage m = {.kind = kAWRun, .slot = (uint32_t)p->slot};
    int fd = -1;
    if (!p->out_sent) {
        if ((fd = region_make(p->out_bytes, &p->out)) < 0) {
            snprintf(p->because, sizeof p->because, "shared memory: %s", strerror(errno));
            end_call(p, kAWNoMemory, p->because);
            return;
        }
        m.out_bytes = p->out.bytes; p->out_sent = 1;
    }
    p->first->fill(p->first, p->in.base);
    p->state = kRunning; p->since = aw_awake(); p->limit = p->first->limit_s;
    if (send_message(w, &m, &fd, fd >= 0)) lose(w, "the child does not read", 1);
    if (fd >= 0) close(fd);
}

// How long the work took: what the child says, unless that is more than passed here. Limits are made from it.
static double took(const AWProgram *p, const AWMessage *m)
{
    const double seen = aw_awake() - p->since;
    return m->seconds < seen ? m->seconds : seen;
}

static void take_built(AWProgram *p, const AWMessage *m)
{
    AWorker *w = p->w;
    char why[200] = "";
    p->bytes = m->bytes; p->device_nodes = (int)m->device_nodes; p->nodes = (int)m->nodes;
    if (m->result == kAWGood) {
        p->state = kBuilt; p->last_use = aw_now(); p->because[0] = 0; w->built++;
        p->out_bytes = p->spec.built ? p->spec.built(p->spec.ctx, p->job.base, why, sizeof why) : p->spec.out_bytes;
        w->held = m->total_bytes ? m->total_bytes : w->held + p->bytes;
        if (!p->out_bytes) { p->refused = 1; snprintf(p->because, sizeof p->because, "%s", why); drop(p); end_all_calls(p, kAWUnfit, why); return; }
        if (p->first) p->first->seconds = took(p, m);
        if (p->first && !p->first->fill) end_call(p, kAWGood, NULL);
        return;
    }
    forget(p);
    if (m->result == kAWNoMemory) {
        if (drop_oldest(w)) return;                                   // room was made: the call is still there and builds again
        p->retry_at = aw_now() + w->cfg.hold_s;
    } else p->refused = 1;
    snprintf(p->because, sizeof p->because, "%s: %s", p->refused ? "not translated" : "memory", m->text);
    end_all_calls(p, p->refused ? kAWRefused : kAWNoMemory, m->text);
}

static void take_ran(AWProgram *p, const AWMessage *m)
{
    AWorker *w = p->w;
    p->last_use = aw_now();
    if (m->total_bytes) w->held = m->total_bytes;
    if (m->result != kAWGood && !w->cfg.patient) { lose(w, m->text, 0); return; }      // a session that failed a run is replaced
    p->state = kBuilt;
    if (m->result == kAWGood) {
        if (p->hold) p->hold->failures = 0;
        w->good_runs++; w->runs++;
        if (p->first) p->first->seconds = took(p, m);
        end_call(p, kAWGood, NULL);
    } else end_call(p, kAWFailed, m->text);
}

static void take_message(AWorker *w)
{
    const AWMessage m = w->in;                                        // from a process that may be under a client file's control
    AWProgram *p = m.slot < kAWSlots ? w->slot[m.slot] : NULL;
    if (!(m.seconds >= 0 && m.seconds < 1e9)) lose(w, "an answer that is not understood", 1);      // not a number either
    else if (w->state == kStarting && m.kind == kAWUp) {
        if (m.result != kAWGood) { lose(w, m.text, 0); return; }
        w->state = kUp; w->said_down = w->bad_starts = 0; w->because[0] = 0;
        say(w, "up: child pid=%d after %.2f s budget=%llu", (int)w->pid, aw_awake() - w->started, (unsigned long long)w->cfg.budget);
    } else if (w->state == kUp && p && m.kind == kAWBuilt && p->state == kBuilding) take_built(p, &m);
    else if (w->state == kUp && p && m.kind == kAWRan && p->state == kRunning) take_ran(p, &m);
    else lose(w, "an answer that is not understood", 1);
}

// The waiting call that came first among the programs that are not at work. NULL: none.
static AWProgram *next_program(const AWorker *w)
{
    AWProgram *best = NULL;
    for (AWProgram *p = w->all; p; p = p->next) if (p->first && !at_work(p) && (!best || p->first->order < best->first->order)) best = p;
    return best;
}

static int deliver(AWorker *w)
{
    int n = 0;
    for (AWCall *c; (c = w->ended); n++) {
        AWProgram *p = c->program;
        if (!(w->ended = c->next)) w->ended_last = &w->ended;
        c->next = NULL;
        if (c->result == kAWGood && c->fill) p->last_use = aw_now();
        w->active = aw_now();
        c->done(c, c->result, c->why);
    }
    return n;
}

int aw_poll(AWorker *w)
{
    if (!w || w->state == kOff) return w ? deliver(w) > 0 : 0;
    int moved = 0;
    double now = aw_now();
    if (w->state == kDown || w->state == kResting || w->state == kIdle) {      // never two children: the old one is gone first
        if (!reap(w, NULL, 0)) { if (aw_awake() >= w->kill_at) kill(w->pid, SIGKILL); }
        else if ((w->state != kDown || now >= w->retry_at) && (next_program(w) || w->wanted)) { start(w); moved = 1; }      // never by the clock alone
    }
    if (w->fd >= 0) for (int r; w->fd >= 0 && (r = receive_message(w)); moved = 1) {
        if (r < 0) lose(w, w->state == kStarting ? "the child ended before it was ready" : "the child ended", 0);
        else take_message(w);
        deliver(w);                                                       // now: the end of the child may be next, and takes the outputs with it
    }
    now = aw_now();
    const double awake = aw_awake();
    if (w->state == kStarting && awake - w->started > w->cfg.open_limit_s) { lose(w, "the child was not ready in time", 1); moved = 1; }
    for (AWProgram *p = w->all; p; p = p->next) if (at_work(p) && awake - p->since > p->limit) {
        lose(w, p->state == kBuilding ? "no answer in time to a build" : "no answer in time to a run", 1);
        moved = 1;
        break;
    }
    moved |= deliver(w) > 0;
    for (AWProgram *p; w->state == kUp && busy(w) < w->cfg.lanes && (p = next_program(w)); moved = 1) {
        if (p->state == kNotBuilt) send_build(p);
        else if (p->first->fill) send_run(p);
        else end_call(p, kAWGood, NULL);
    }
    while (w->state == kUp && w->held > w->cfg.budget && programs_in(w) > 1 && drop_oldest(w)) moved = 1;      // the last one stays, whatever its size
    for (int i = 0; i < kAWSlots && w->state == kUp; i++) {
        AWProgram *p = w->slot[i];
        if (p && !at_work(p) && !p->first && now - p->last_use > w->cfg.release_s) { drop(p); moved = 1; }
    }
    if (w->state == kUp && w->cfg.idle_s > 0 && !busy(w) && !next_program(w) && now - w->active >= w->cfg.idle_s) {
        // In order, as a loss is not: the child leaves when its socket closes, its programs are built again when called.
        say(w, "idle: no call for %.1f s; the child ends, a second call within %g s starts it again", now - w->active, w->cfg.idle_s);
        snprintf(w->because, sizeof w->because, "idle end: no call for %g s", w->cfg.idle_s);
        w->idle_now = 0;
        for (AWProgram *p = w->all; p; p = p->next) forget(p);
        close(w->fd); w->fd = -1;
        w->kill_at = awake + kLeaveSeconds; w->state = kIdle; w->held = 0; w->in_got = 0;
        moved = 1;
    }
    if (w->state == kUp && w->cfg.on_demand && !programs_in(w) && !next_program(w) && awake - w->started > 1) {
        close(w->fd); w->fd = -1;                                         // nothing in it any more: its memory goes with it
        w->kill_at = awake + kLeaveSeconds; w->state = kResting; w->held = 0;
        moved = 1;
    }
    return moved | (deliver(w) > 0);
}

int aw_fd(const AWorker *w) { return w ? w->fd : -1; }

double aw_wake(const AWorker *w)
{
    double at = 1e30;
    const double now = aw_now(), awake = aw_awake();
    if (w && w->ended) return 0;
    if (!w || w->state == kOff) return at;
    const int waits = w->state == kResting || w->state == kIdle || (w->state == kDown && now >= w->retry_at);      // for a call
    if ((next_program(w) || w->wanted) && ((w->state == kUp && busy(w) < w->cfg.lanes) || (waits && w->pid <= 0))) return 0;
    if (w->state == kUp && w->cfg.on_demand && !programs_in(w)) at = now + (w->started + 1 - awake);
    if (w->state == kUp && w->cfg.idle_s > 0 && !busy(w) && !next_program(w) && w->active + w->cfg.idle_s < at) at = w->active + w->cfg.idle_s;
    if ((w->state == kDown || w->state == kResting || w->state == kIdle) && w->pid > 0) at = now + 0.01;      // an old child is on its way out
    else if (w->state == kStarting) at = now + (w->started + w->cfg.open_limit_s - awake);
    for (const AWProgram *p = w->all; p; p = p->next) {
        double t = 1e30;
        if (at_work(p)) t = now + (p->since + p->limit - awake);
        else if (p->first && w->state == kDown && w->pid <= 0) t = w->retry_at;
        else if (p->slot >= 0) t = p->last_use + w->cfg.release_s;
        if (t < at) at = t;
    }
    return at > now ? at - now : 0;
}

int aw_outlook(const AWorker *w)
{
    if (!w || w->state == kOff) return -2;
    if (w->state == kDown && aw_now() < w->retry_at) return -1;
    return w->state == kUp ? 1 : w->state == kStarting ? 0 : 2;
}

AWorker *aw_create(const AWConfig *config, FILE *log)
{
    AWorker *w = calloc(1, sizeof *w);
    if (!w) return NULL;
    w->cfg = *config; w->log = log; w->fd = -1; w->ended_last = &w->ended;
    snprintf(w->name, sizeof w->name, "%s", config->name);
    snprintf(w->child, sizeof w->child, "%s", config->child);
    for (int i = 0; i < kAWMaxArgs && config->args[i]; i++) snprintf(w->arg[i], sizeof w->arg[i], "%s", config->args[i]);
    AWConfig *c = &w->cfg;
    if (c->lanes < 1) c->lanes = 1;
    if (!c->budget) c->budget = 512ull << 20;
    if (c->max_programs < 1 || c->max_programs > kAWSlots) c->max_programs = kAWSlots;
    if (c->lanes > c->max_programs) c->lanes = c->max_programs;
    if (!(c->open_limit_s > 0)) c->open_limit_s = 20;
    if (!(c->retry_s > 0)) c->retry_s = 30;
    if (!(c->retry_max_s > 0)) c->retry_max_s = 3600;
    if (c->forget < 1) c->forget = 100;
    if (!(c->hold_s > 0)) c->hold_s = 60;
    if (!(c->release_s > 0)) c->release_s = 600;
    if (access(w->child, X_OK)) {
        snprintf(w->because, sizeof w->because, "no child: %s", strerror(errno));
        say(w, "off: %s (%s)", w->because, w->child);
        return w;                                                         // kOff
    }
    w->state = kResting;
    if (!c->on_demand) start(w);
    return w;
}

void aw_destroy(AWorker *const *w, int n, double end)
{
    // Closing every socket tells all children to leave. Removing individual
    // programs here could send more messages or wait for a busy child.
    for (int i = 0; i < n; i++) if (w[i] && w[i]->fd >= 0) close(w[i]->fd);
    for (int i = 0; i < n; i++) if (w[i] && !reap_until(w[i], end, NULL, 0)) kill(w[i]->pid, SIGKILL);
    // Readers and workers share end. A slow exit must not start a new second for every PID.
    const double reap_end = end + 1;
    for (int i = 0; i < n; i++) if (w[i]) {
        reap_until(w[i], reap_end, NULL, 0);
        while (w[i]->all) {
            AWProgram *p = w[i]->all;
            w[i]->all = p->next;
            forget(p);
            free(p);
        }
        free(w[i]);
    }
}

// ---- programs

AWProgram *aw_add(AWorker *w, const AWSpec *spec, AWHold *hold)
{
    AWProgram *p = w ? calloc(1, sizeof *p) : NULL;
    if (!p) return NULL;
    p->w = w; p->spec = *spec; p->hold = hold; p->slot = -1; p->last = &p->first;
    p->next = w->all; w->all = p;
    return p;
}

void aw_remove(AWProgram *p)
{
    if (!p) return;
    AWorker *w = p->w;
    p->first = NULL; p->last = &p->first;
    if (at_work(p)) lose(w, "a program was removed while at work", w->cfg.patient);        // only when the helper ends; a session is closed in order
    drop(p);
    for (AWCall **at = &w->ended; *at;) if ((*at)->program == p) *at = (*at)->next; else at = &(*at)->next;
    for (w->ended_last = &w->ended; *w->ended_last;) w->ended_last = &(*w->ended_last)->next;
    for (AWProgram **at = &w->all; *at; at = &(*at)->next) if (*at == p) { *at = p->next; break; }
    free(p);
}

// The program itself would take a call (whatever its worker's state).
static int ready(const AWProgram *p, double now) { return !p->refused && !(p->hold && p->hold->until > now) && !(p->slot < 0 && p->retry_at > now); }

int aw_usable(AWProgram *p)
{
    if (!p) return 0;
    const AWorker *w = p->w;
    if (w->state == kOff || (!w->cfg.patient && w->state != kUp)) return 0;
    return ready(p, aw_now());
}

// A call that a worker which is not patient does not take, as its child is not up, runs elsewhere; it may start the child
// again (a wake). Down after a loss or a failed start: the first call past the retry delay does, the one call is enough.
// Idle: only a call within idle_s of the call before it that found the child idle (per worker: one timestamp for all
// clients, as the DSP's power is the worker's) does; the first after a quiet time only leaves its time, so a client that
// calls more rarely stays elsewhere with the DSP asleep. A program the child would not take (refused, held after a failure
// in it, waiting for memory) starts nothing and is not counted; programs without a DSP form never call this worker.
static void wake(AWorker *w, const AWProgram *p, double now)
{
    if (w->wanted || !ready(p, now)) return;
    if (w->state == kDown && now >= w->retry_at) {
        w->wanted = 1;
        say(w, "wake: a call %.1f s after the child went down; it starts again", now - (w->retry_at - w->delay));
    } else if (w->state == kIdle) {
        const double gap = w->idle_call > 0 ? now - w->idle_call : -1;
        w->idle_call = now;
        if (gap >= 0 && gap < w->cfg.idle_s) {
            w->wanted = 1;
            say(w, "wake: a second call while idle, %.1f s after the one before; the child starts again", gap);
            return;
        }
        w->idle_calls++;
        if (!w->idle_now++) say(w, "idle call: served elsewhere, the child stays ended until a call within %g s of this one", w->cfg.idle_s);
        snprintf(w->because, sizeof w->because, "idle end: no call for %g s; %u call%s since, none within %g s of the one before", w->cfg.idle_s, w->idle_now,
                 w->idle_now == 1 ? "" : "s", w->cfg.idle_s);
    }
}

int aw_call(AWProgram *p, AWCall *call)
{
    if (p && !p->w->cfg.patient) wake(p->w, p, aw_now());
    if (!aw_usable(p)) return -1;
    p->w->active = aw_now();
    call->next = NULL; call->order = ++p->w->order; call->program = p; call->result = 0; call->seconds = 0; call->why[0] = 0;
    *p->last = call; p->last = &call->next;
    return 0;
}

int aw_cancel(AWCall *call)
{
    AWProgram *p = call->program;
    for (AWCall **at = p ? &p->first : NULL; at && *at; at = &(*at)->next) if (*at == call) {
        if (at == &p->first && at_work(p)) return 0;
        if (!(*at = call->next)) p->last = at;
        call->next = NULL;
        return 1;
    }
    return 0;
}

const void *aw_output(const AWProgram *p) { return p->out.base; }

AWInfo aw_info(const AWProgram *p)
{
    if (!p) return (AWInfo){0, 0, 0, "not translated"};
    const AWorker *w = p->w;
    const char *why = p->refused ? p->because : w->state == kOff || (!w->cfg.patient && w->state != kUp) ? (w->because[0] ? w->because : "the session is starting") :
                      p->hold && p->hold->until > aw_now() ? "held after a failure in it" : p->slot < 0 && p->retry_at > aw_now() ? p->because : "";
    return (AWInfo){p->slot >= 0 ? p->bytes : 0, p->device_nodes, p->nodes, why};
}

void aw_write_state(const AWorker *w, FILE *out)
{
    char idle[80] = "";
    if (!w) return;
    if (w->cfg.idle_s > 0 && w->idle_call > 0) snprintf(idle, sizeof idle, " idle_calls=%u idle_call_age_s=%.1f", w->idle_calls, aw_now() - w->idle_call);
    else if (w->cfg.idle_s > 0) snprintf(idle, sizeof idle, " idle_calls=0 idle_call_age_s=-");
    fprintf(out, "%s state=%s starts=%u lost=%u builds=%u runs=%u programs=%d bytes=%llu budget=%llu at_work=%d%s%s%s\n", w->name, kStateName[w->state], w->starts, w->lost, w->built,
            w->runs, programs_in(w), (unsigned long long)w->held, (unsigned long long)w->cfg.budget, busy(w), idle, w->because[0] ? " because=" : "", w->because);
}
