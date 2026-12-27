// SPDX-License-Identifier: GPL-2.0-or-later
// Host only. Include the real task table and helper, with private preferences,
// simulated child statuses and an inert log. No task or service is started.
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <stdint.h>
#include <syslog.h>
#include <notify.h>
#include <Block.h>

static FILE *preferences(const char *path, const char *mode)
{
    assert(!strcmp(mode, "r"));
    return fopen(strrchr(path, '/') + 1, mode);
}

static int outcome;
static pid_t collect(pid_t pid, int *status, int flags)
{
    assert(pid == 42 && flags == WNOHANG);
    *status = outcome;
    return pid;
}

static void (^post_login)(int);
static uint32_t subscribe(const char *name, int *token, dispatch_queue_t queue, void (^handler)(int))
{
    assert(!strcmp(name, "com.unixnu.piano.slim.session") && queue);
    *token = 1;
    post_login = Block_copy(handler);
    return NOTIFY_STATUS_OK;
}

static uint64_t simulated_time;
#define clock_gettime_nsec_np(clock) simulated_time
#define notify_register_dispatch subscribe
#define main helper_main
#define fopen preferences
#define waitpid collect
static void quiet(int priority, const char *msg, ...) { (void)priority; (void)msg; }
#define syslog quiet
#include "PianoHelper.c"
#undef syslog
#undef waitpid
#undef fopen
#undef main

#define LABEL "com.unixnu.piano-"
static const char *const desktop[] = {"camera-default", "osk-watch", "passd-policy", "rotated", "slim-session"};

static const struct Task *lookup(const char *name)
{
    for (size_t i = 0; i < COUNT(tasks); i++)
        if (!strcmp(tasks[i].label + strlen(LABEL), name))
            return &tasks[i];
    return NULL;
}

static bool off(const char *name, uid_t uid)
{
    const struct Task *task = lookup(name);
    assert(task);
    bool disabled[COUNT(tasks)] = {0};
    read_disabled(disabled);
    assert(read_migrated(task->scope, uid, disabled) == 0);
    return disabled[task - tasks];
}

static void choices(void)
{
    assert(!lookup("aerial-idle-still") && !lookup("coreimage-restore") && !lookup("login-front"));
    assert(!strcmp(lookup("osk-watch")->argv[0], "/usr/local/libexec/piano-osk"));
    assert(!strcmp(lookup("osk-watch-loginwindow")->argv[0], "/usr/local/libexec/piano-osk"));
    assert(!strcmp(lookup("slim-session")->argv[2], "com.unixnu.piano.slim.session"));
    const char *states[] = {"unregistered", "default-off", "enabled", "disabled", "pending"};
    for (size_t s = 0; s < COUNT(states); s++) {
        FILE *file = fopen(strrchr(MIGRATED, '/') + 1, "w");
        assert(file);
        for (size_t i = 0; i < COUNT(desktop); i++)
            fprintf(file, "gui/501 " LABEL "%s %s extra\n", desktop[i], states[s]);
        fprintf(file, "gui/0 " LABEL "rotated-loginwindow pending\n"
                      "system\t" LABEL "brightness-sync  disabled\textra\n"
                      "system " LABEL "brightness-sync default-off\n");
        assert(!fclose(file));
        for (size_t i = 0; i < COUNT(desktop); i++) {
            assert(lookup(desktop[i])->scope == AQUA);
            assert(off(desktop[i], 501) == (s >= 3));
            assert(!off(desktop[i], 502));
        }
        assert(off("rotated-loginwindow", 501) && off("brightness-sync", 501));
    }
    FILE *file = fopen(strrchr(PREFERENCES, '/') + 1, "w");
    assert(file);
    fprintf(file, LABEL "rotated\r\n" LABEL "osk-watch\n");
    assert(!fclose(file));
    assert(off("rotated", 502) && off("osk-watch", 502) && !off("camera-default", 502));
}

static void complete(const struct Task *task, struct Child *child, int dir, int status, uint64_t now)
{
    simulated_time = now;
    assert(!child->pid && next_start(child) <= now);
    started(task, child, now);
    child->ran = child->executable;
    child->pid = 42;
    assert(next_start(child) == UINT64_MAX);
    outcome = status;
    reap(dir, "boot:1", task, child, false);
    assert(!child->pid);
}

static void once(void)
{
    int dir = open(".", O_DIRECTORY | O_RDONLY);
    assert(dir >= 0);
    unsigned seen = 0;
    for (size_t i = 0; i < COUNT(tasks); i++) {
        const struct Task *task = &tasks[i];
        if (!(task->flags & ONLY_ONCE) && !(task->scope == AQUA && run_once(task)))
            continue;
        if (!strcmp(task->label, LABEL "store-apps"))
            continue;   // one pass a login; a failed one waits for the next login
        struct Child child = {.pending = true};
        // A child can handle the helper's SIGTERM and return zero.
        child.pid = 42;
        child.kill_at = NS;
        outcome = 0;
        reap(dir, "boot:1", task, &child, true);
        assert(!already_finished(dir, "boot:1", task, &child));
        child = (struct Child){.pending = true};
        complete(task, &child, dir, 3 << 8, 0);
        assert(!already_finished(dir, "boot:1", task, &child));
        assert(next_start(&child) > 0 && next_start(&child) != UINT64_MAX);
        complete(task, &child, dir, SIGTERM, next_start(&child));
        assert(!already_finished(dir, "boot:1", task, &child));
        assert(next_start(&child) != UINT64_MAX);
        complete(task, &child, dir, 0, next_start(&child));
        assert(next_start(&child) == UINT64_MAX);
        assert(already_finished(dir, "boot:1", task, &child));
        assert(!already_finished(dir, "boot:2", task, &child));
        child.executable.st_ino++;
        assert(!already_finished(dir, "boot:1", task, &child));
        seen++;
    }
    assert(seen >= 11);
    close(dir);
}

static void receive(int queue, short filter, struct Watch *watch)
{
    struct kevent event;
    struct timespec timeout = {.tv_sec = 1};
    assert(kevent(queue, NULL, 0, &event, 1, &timeout) == 1);
    assert(event.filter == filter && !(event.flags & EV_ERROR) && event.udata == watch);
}

static void dependencies(void)
{
    int queue = kqueue();
    assert(queue >= 0);
    struct Task task = *lookup("first-login");
    struct Child child = {0};
    struct Watch watch = {.fd = -1};
    char program[PATH_MAX], pending[PATH_MAX], root[PATH_MAX];
    assert(getcwd(root, sizeof(root)));
    assert(snprintf(program, sizeof(program), "%s/worker", root) < (int)sizeof(program));
    assert(snprintf(pending, sizeof(pending), "%s/pending", root) < (int)sizeof(pending));
    task.payload = program;
    task.path = pending;
    assert(mkdir(pending, 0700) == 0);
    watch_program(queue, &task, &child, &watch, true, 0);
    assert(!child.available && watch.fd >= 0);
    assert(!close(open("worker", O_WRONLY | O_CREAT, 0700)));
    receive(queue, EVFILT_VNODE, &watch);
    watch_program(queue, &task, &child, &watch, false, 61 * NS);
    assert(child.available && next_start(&child) == UINT64_MAX);
    assert(!close(open("pending/501", O_WRONLY | O_CREAT, 0600)));
    receive(queue, EVFILT_VNODE, &watch);
    assert(!path_event(queue, &task, &child, &watch));
    ready(&child);
    assert(next_start(&child) <= 61 * NS);
    started(&task, &child, 61 * NS);
    child.pid = 42;
    // A login before the worker exits should bypass its remaining delay,
    // without a second concurrent worker.
    watch_login(queue);
    assert(post_login);
    post_login(1);
    receive(queue, EVFILT_USER, NULL);
    wake_queue(&task, &child);
    assert(next_start(&child) == UINT64_MAX);
    finished(&task, &child, false);
    assert(next_start(&child) <= 61 * NS);
    complete(&task, &child, -1, 0, 61 * NS);
    assert(next_start(&child) > 61 * NS && next_start(&child) != UINT64_MAX);
    assert(!unlink("pending/501"));
    receive(queue, EVFILT_VNODE, &watch);
    assert(!path_event(queue, &task, &child, &watch));
    wake_queue(&task, &child);
    assert(next_start(&child) == UINT64_MAX);
    Block_release(post_login);
    close(watch.fd);
    close(queue);
}

static void failures(void)
{
    const char *names[] = {"brightness-sync", "keepawake", "spotlight-scope", "rotated-loginwindow",
                           "osk-watch-loginwindow", "rotated", "osk-watch", "pen"};
    for (size_t i = 0; i < COUNT(names); i++) {
        const struct Task *task = lookup(names[i]);
        assert(!task->throttle && task->flags & ON_FAILURE);
        struct Child child = {.pending = true};
        uint64_t now = 0, previous = 0;
        for (unsigned attempt = 0; attempt < 12; attempt++) {
            complete(task, &child, -1, 1 << 8, now);
            uint64_t due = next_start(&child);
            assert(due != UINT64_MAX && due > now && due - now > previous);
            previous = due - now;
            now = due;
        }
        assert(now > 60 * NS);
        complete(task, &child, -1, 0, now);
        assert(next_start(&child) == UINT64_MAX);
    }
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    char root[] = "startup4.XXXXXX";
    assert(mkdtemp(root) && !chdir(root));
    if (!strcmp(argv[1], "choices")) choices();
    else if (!strcmp(argv[1], "once")) once();
    else if (!strcmp(argv[1], "dependencies")) dependencies();
    else if (!strcmp(argv[1], "failures")) failures();
    else return EX_USAGE;
    puts("ok");
    return 0;
}
