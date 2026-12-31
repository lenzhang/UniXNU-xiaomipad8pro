// SPDX-License-Identifier: GPL-2.0-or-later
// Drive supervise() itself. Only the task receipts touch disk. Never spawn a
// program, signal a process, subscribe to notifications or use host preferences.
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#define PREFIX "com.unixnu.piano-"
static const char *session_id = "boot:1";
static uid_t user;
static uint64_t now;
static int exiting, late, opt_out;
static struct {
    const char *program;
    unsigned calls;
    pid_t pid;
    int status;
    unsigned successes;
} runs[] = {
    {.program = "piano-camera-default"},
    {.program = "piano-osk"},
    {.program = "piano-passd-policy"},
    {.program = "piano-rotated"},
    {.program = "notifyutil"},
    {.program = "piano-icloud"},
    {.program = "piano-store-apps"},
    {.program = "piano-pen-rate"},
    {.program = "piano-pen-agent"},
    {.program = "PianoTouchKeyboard"},
    {.program = "piano-panel-rate"},
    {.program = "piano-unlock-ctl"},
    {.program = "piano-wallpaper-sync"},
};
enum { CAMERA, OSK, POLICY, ROTATION, LOGIN, CLOUD, STORE, PENRATE, PEN, KEYBOARD, PANELRATE, UNLOCK, WALLPAPER, RUNS };

// Runs until its session ends.
static int stays(size_t i)
{
    return i == ROTATION || i == OSK || i >= PENRATE;
}

static int state(char *identity, size_t size)
{
    strlcpy(identity, session_id, size);
    return open(".", O_RDONLY | O_DIRECTORY);
}

static int installed(const char *path, struct stat *out)
{
    assert(*path == '/');
    *out = (struct stat){.st_ino = 5};
    return 0;
}

static int no_legacy(const char *path, struct stat *out)
{
    (void)path;
    (void)out;
    errno = ENOENT;
    return -1;
}

static FILE *preferences(const char *path, const char *mode)
{
    assert(!strcmp(mode, "r"));
    return fopen(strrchr(path, '/') + 1, mode);
}

static int launch(pid_t *pid, const char *path)
{
    size_t i = 0;
    while (i < sizeof(runs) / sizeof(*runs) && strcmp(strrchr(path, '/') + 1, runs[i].program))
        i++;
    assert(i < sizeof(runs) / sizeof(*runs) && !runs[i].pid && !exiting);
    assert(user || i == OSK || i == ROTATION || i == KEYBOARD);
    assert(!opt_out || i >= LOGIN);
    assert(++runs[i].calls < 20);  // a looping retry must fail the fixture
    if (late && i == CAMERA && runs[i].calls == 1)
        return EAGAIN;
    *pid = runs[i].pid = (pid_t)i + 40;
    const unsigned seconds[RUNS] = {11, 61, 16, 62, 0, 30, 0, 61, 61, 61, 61, 61, 61};
    if (late && now < seconds[i] * UINT64_C(1000000000))
        runs[i].status = i == ROTATION ? SIGABRT : 1 << 8;
    else {
        assert(++runs[i].successes == 1);
        runs[i].status = stays(i) ? -1 : 0;
    }
    return 0;
}

static int terminate(pid_t pid, int sig)
{
    assert(exiting && sig == SIGTERM && pid >= 40 && pid < 40 + RUNS && stays((size_t)pid - 40));
    assert(runs[pid - 40].pid == pid);
    runs[pid - 40].status = sig;
    return 0;
}

static pid_t collect(pid_t pid, int *status, int flags)
{
    assert(flags == WNOHANG && pid >= 40 && pid < 40 + RUNS);
    assert(runs[pid - 40].pid == pid);
    if (runs[pid - 40].status < 0)
        return 0;
    *status = runs[pid - 40].status;
    runs[pid - 40].pid = 0;
    return pid;
}

static int poll_event(int queue, const struct kevent *changes, int n, struct kevent *event,
                      int count, const struct timespec *timeout)
{
    (void)queue;
    if (changes) {
        assert(n == 4 && !event && !count);
        return 0;
    }
    assert(n == 0 && count == 1 && !exiting);
    for (size_t i = 0; i < sizeof(runs) / sizeof(*runs); i++) {
        if (runs[i].pid && runs[i].status >= 0) {
            EV_SET(event, SIGCHLD, EVFILT_SIGNAL, 0, 0, 1, NULL);
            return 1;
        }
    }
    if (timeout) {
        assert(timeout->tv_sec > 0 || timeout->tv_nsec > 0);
        now += timeout->tv_sec * UINT64_C(1000000000) + timeout->tv_nsec;
        assert(now < 90 * UINT64_C(1000000000));
        return 0;
    }
    exiting = 1;
    EV_SET(event, SIGTERM, EVFILT_SIGNAL, 0, 0, 1, NULL);
    return 1;
}

static void quiet(int priority, const char *msg, ...) { (void)priority; (void)msg; }
#define main helper_main
#define fopen preferences
#define stat(path, out) installed(path, out)
#define lstat no_legacy
#define syslog quiet
#define getuid() user
#define sigprocmask(...) 0
#define clock_gettime_nsec_np(clock) now
#define kevent(...) poll_event(__VA_ARGS__)
#define kill terminate
#define waitpid collect
#define posix_spawn(pid, path, ...) launch(pid, path)
#include "session-helper.c"
#undef main
#undef fopen

static void session(uid_t uid, int slow, int restart)
{
    for (size_t i = 0; i < COUNT(runs); i++) {
        assert(!runs[i].pid);
        runs[i].calls = runs[i].successes = 0;
    }
    user = uid;
    late = slow;
    now = exiting = 0;
    assert(supervise(user ? AQUA : LOGINWINDOW) == 0 && exiting);
    for (size_t i = 0; i < COUNT(runs); i++) {
        bool daemon = i == ROTATION || i == OSK || i == KEYBOARD;
        bool every_session = i == CLOUD || stays(i);  // the account state is its receipt; the others run for the session
        bool expected = opt_out ? i >= LOGIN : daemon || (user && (!restart || every_session));
        assert(!runs[i].pid && runs[i].successes == (unsigned)expected);
        if (slow && expected && i != LOGIN && i != STORE)
            assert(runs[i].calls > 1);
        else
            assert(runs[i].calls == (unsigned)expected);
    }
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    char root[] = "session.XXXXXX";
    assert(mkdtemp(root) && !chdir(root));
    FILE *file = fopen(strrchr(MIGRATED, '/') + 1, "w");
    assert(file);
    fprintf(file, "gui/501 " PREFIX "rotated unregistered\ngui/501 " PREFIX "osk-watch default-off\n"
                  "gui/502 " PREFIX "rotated disabled\ngui/502 " PREFIX "osk-watch pending\n");
    assert(!fclose(file));
    if (!strcmp(argv[1], "autologin")) {
        session(501, 1, 0);
        session(501, 0, 1);
        session_id = "boot:2";
        session(501, 0, 0);
    } else if (!strcmp(argv[1], "handoff")) {
        session(0, 0, 0);
        session(501, 0, 0);
    } else if (!strcmp(argv[1], "opt-out")) {
        opt_out = 1;
        file = fopen(strrchr(PREFERENCES, '/') + 1, "w");
        assert(file);
        fprintf(file, PREFIX "camera-default\n" PREFIX "passd-policy\n");
        assert(!fclose(file));
        session(502, 0, 0);
    } else return EX_USAGE;
    puts("ok");
    return 0;
}
