// SPDX-License-Identifier: GPL-2.0-or-later
// Host only. Include the real task table and helper, with private preferences,
// simulated child statuses and an inert log. No task or service is started.
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <syslog.h>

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
        fprintf(file, "gui/0 " LABEL "rotated-loginwindow pending\n");
        assert(!fclose(file));
        for (size_t i = 0; i < COUNT(desktop); i++) {
            assert(lookup(desktop[i])->scope == AQUA);
            assert(off(desktop[i], 501) == (s >= 3));
            assert(!off(desktop[i], 502));
        }
        assert(off("rotated-loginwindow", 501));
    }
    FILE *file = fopen(strrchr(PREFERENCES, '/') + 1, "w");
    assert(file);
    fprintf(file, LABEL "rotated\r\n" LABEL "osk-watch\n");
    assert(!fclose(file));
    assert(off("rotated", 502) && off("osk-watch", 502) && !off("camera-default", 502));
}

static void complete(const struct Task *task, struct Child *child, int dir, int status, uint64_t now)
{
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
        struct Child child = {.pending = true};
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

int main(int argc, char **argv)
{
    assert(argc == 2);
    char root[] = "startup4.XXXXXX";
    assert(mkdtemp(root) && !chdir(root));
    if (!strcmp(argv[1], "choices")) choices();
    else if (!strcmp(argv[1], "once")) once();
    else return EX_USAGE;
    puts("ok");
    return 0;
}
