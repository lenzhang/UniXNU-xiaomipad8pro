// SPDX-License-Identifier: GPL-2.0-or-later
#define main support_main
#include "PianoHelper.c"
#undef main
#include <assert.h>

static void launch(const struct Task *task, struct Child *child, uint64_t now, unsigned *calls)
{
    assert(next_start(child) <= now);
    started(task, child, now);
    child->pid = 1; // fake launcher, never passed to reaping or signal delivery
    (*calls)++;
}

static void inventory(void)
{
    const char *scopes[] = {"system", "aqua", "loginwindow"};
    for (size_t i = 0; i < COUNT(tasks); i++) {
        const struct Task *task = &tasks[i];
        printf("%s\t%s\t%u\t%u\t%u\t%s\t%s\t%s\t%s\t%s\t%s", scopes[task->scope], task->label,
               task->flags, task->throttle, task->stop, task->payload ? task->payload : "", task->legacy ? task->legacy : "",
               task->path ? task->path : "",
               task->environment ? task->environment : "", task->output ? task->output : "", task->error ? task->error : "");
        for (size_t arg = 0; task->argv[arg]; arg++)
            printf("\t%s", task->argv[arg]);
        putchar('\n');
    }
}

static void retry(void)
{
    const struct Task task = {.flags = AT_LOAD | ON_FAILURE, .throttle = 10};
    struct Child child = {.pending = true};
    unsigned calls = 0;
    launch(&task, &child, 0, &calls);
    assert(next_start(&child) == UINT64_MAX);
    finished(&task, &child, true);
    assert(next_start(&child) == 10 * NS);
    launch(&task, &child, 10 * NS, &calls);
    finished(&task, &child, false);
    assert(next_start(&child) == UINT64_MAX);
    assert(calls == 2);

    struct Task always = {.flags = AT_LOAD | ALWAYS, .throttle = 5};
    child = (struct Child){.pending = true};
    launch(&always, &child, 0, &calls);
    finished(&always, &child, false);
    launch(&always, &child, 5 * NS, &calls);
    finished(&always, &child, true);
    assert(next_start(&child) == 10 * NS);
    assert(calls == 4);
}

static void event(int queue, const struct Task *task, struct Child *child, struct Watch *watch)
{
    struct timespec timeout = {.tv_sec = 2};
    struct kevent signal;
    assert(kevent(queue, NULL, 0, &signal, 1, &timeout) == 1);
    assert(signal.filter == EVFILT_VNODE && signal.udata == watch);
    assert(path_event(queue, task, child, watch) == 0);
}

static void create(const char *path)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0);
    assert(write(fd, "x", 1) == 1);
    assert(close(fd) == 0);
}

static void paths(const char *root)
{
    char directory[PATH_MAX], entry[PATH_MAX];
    assert(snprintf(directory, sizeof(directory), "%s/state/pending", root) < (int)sizeof(directory));
    assert(snprintf(entry, sizeof(entry), "%s/501", directory) < (int)sizeof(entry));
    const struct Task task = {.flags = QUEUE, .path = directory, .throttle = 15};
    struct Child child = {0};
    struct Watch watch = {.fd = -1};
    int queue = kqueue();
    assert(queue >= 0);
    assert(bind_path(queue, directory, &watch) == 0);   // absent: its closest existing ancestor is watched
    assert(next_start(&child) == UINT64_MAX);
    char *slash = strrchr(directory, '/');
    *slash = '\0';
    assert(mkdir(directory, 0700) == 0);
    event(queue, &(struct Task){.flags = QUEUE, .path = entry}, &child, &watch);
    *slash = '/';
    assert(mkdir(directory, 0700) == 0);
    event(queue, &task, &child, &watch);
    assert(!child.queued);
    create(entry);
    event(queue, &task, &child, &watch);
    unsigned calls = 0;
    launch(&task, &child, 0, &calls);
    finished(&task, &child, false);
    assert(next_start(&child) == 15 * NS);
    assert(unlink(entry) == 0);
    event(queue, &task, &child, &watch);
    assert(next_start(&child) == UINT64_MAX && calls == 1);
    close(watch.fd);
    close(queue);
}

// One run of a one-shot under a helper, as supervise() does it: false when it already finished in this boot.
static bool begin(int directory, const struct Task *task, struct Child *child)
{
    *child = (struct Child){0};
    refresh(task, child, true, uptime());
    if (already_finished(directory, "boot", task, child))
        return false;
    child->ran = child->executable;
    assert(spawn_task(task, &child->pid) == 0);
    return true;
}

static void end(int directory, const struct Task *task, struct Child *child)
{
    for (int i = 0; child->pid && i < 1000; i++) {
        reap(directory, "boot", task, child, false);
        usleep(5000);
    }
    assert(!child->pid);
}

static void once(const char *root)
{
    char program[PATH_MAX], started[PATH_MAX], pass[PATH_MAX], next[PATH_MAX];
    assert(snprintf(program, sizeof(program), "%s/program", root) < (int)sizeof(program));
    assert(snprintf(started, sizeof(started), "%s/started", root) < (int)sizeof(started));
    assert(snprintf(pass, sizeof(pass), "%s/pass", root) < (int)sizeof(pass));
    assert(snprintf(next, sizeof(next), "%s/next", root) < (int)sizeof(next));
    create(program);
    int directory = open(root, O_RDONLY | O_DIRECTORY);
    assert(directory >= 0);
    // Wait for the file "pass" and succeed. startup4 also checks nonzero exit and retry.
    const char *const argv[] = {"/bin/sh", "-c", ": > \"$0\"; while [ ! -e \"$1\" ]; do sleep 0.02; done; exit 0", started, pass, NULL};
    const struct Task task = {.label = "once", .argv = argv, .flags = AT_LOAD | ONLY_ONCE, .payload = program};
    struct Child child;

    // The helper dies in the middle and launchd ends its process group.
    pid_t helper = fork();
    assert(helper >= 0);
    if (!helper) {
        setpgid(0, 0);
        begin(directory, &task, &child);
        end(directory, &task, &child);
        _exit(0);
    }
    for (int i = 0; access(started, F_OK) && i < 1000; i++)
        usleep(5000);
    assert(!access(started, F_OK) && kill(-helper, SIGKILL) == 0 && waitpid(helper, NULL, 0) == helper);

    // The next helper runs it again. Stopped by the helper: not finished either.
    assert(begin(directory, &task, &child));
    stop_child(&task, &child, uptime());
    end(directory, &task, &child);
    assert(begin(directory, &task, &child));
    // It ends by itself after its program was replaced: that finishes the program that ran, not the new one.
    create(next);
    assert(rename(next, program) == 0);
    assert(stat(program, &child.executable) == 0);
    create(pass);
    end(directory, &task, &child);
    assert(begin(directory, &task, &child));
    end(directory, &task, &child);
    assert(!begin(directory, &task, &child));
    close(directory);
}

int main(int argc, char *argv[])
{
    assert(argc >= 2);
    if (!strcmp(argv[1], "inventory"))
        inventory();
    else if (!strcmp(argv[1], "retry"))
        retry();
    else if (!strcmp(argv[1], "paths") && argc == 3)
        paths(argv[2]);
    else if (!strcmp(argv[1], "once") && argc == 3)
        once(argv[2]);
    else
        return EX_USAGE;
    return 0;
}
