// SPDX-License-Identifier: GPL-2.0-or-later
#define main support_main
#include "PianoSupport.c"
#undef main
#include <assert.h>

static void launch(const struct Task *task, struct Child *child, uint64_t now, unsigned *calls)
{
    assert(next_start(task, child, now) <= now);
    started(task, child, now);
    child->pid = 1; // fake launcher, never passed to reaping or signal delivery
    (*calls)++;
}

static void inventory(void)
{
    const char *scopes[] = {"system", "aqua", "loginwindow"};
    for (size_t i = 0; i < COUNT(tasks); i++) {
        const struct Task *task = &tasks[i];
        printf("%s\t%s\t%u\t%u\t%u\t%s\t%s\t%s\t%s", scopes[task->scope], task->label,
               task->flags, task->throttle, task->interval, task->path ? task->path : "",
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
    assert(next_start(&task, &child, NS) == UINT64_MAX);
    finished(&task, &child, true);
    assert(next_start(&task, &child, NS) == 10 * NS);
    launch(&task, &child, 10 * NS, &calls);
    finished(&task, &child, false);
    assert(next_start(&task, &child, 40 * NS) == UINT64_MAX);
    assert(calls == 2);

    struct Task always = {.flags = AT_LOAD | ALWAYS, .throttle = 5};
    child = (struct Child){.pending = true};
    launch(&always, &child, 0, &calls);
    finished(&always, &child, false);
    launch(&always, &child, 5 * NS, &calls);
    finished(&always, &child, true);
    assert(next_start(&always, &child, 50 * NS) == 10 * NS);
    assert(calls == 4);
}

static void interval(void)
{
    struct Task task = {.interval = 10};
    struct Child child = {.tick = 10 * NS};
    unsigned calls = 0;
    assert(next_start(&task, &child, 9 * NS) == 10 * NS);
    launch(&task, &child, 10 * NS, &calls);
    assert(next_start(&task, &child, 23 * NS) == 30 * NS);
    finished(&task, &child, false);
    assert(next_start(&task, &child, 29 * NS) == 30 * NS);
    launch(&task, &child, 30 * NS, &calls);
    assert(calls == 2);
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
    char watched[PATH_MAX], queue_path[PATH_MAX], entry[PATH_MAX];
    assert(snprintf(watched, sizeof(watched), "%s/file", root) < (int)sizeof(watched));
    assert(snprintf(queue_path, sizeof(queue_path), "%s/pending", root) < (int)sizeof(queue_path));
    assert(snprintf(entry, sizeof(entry), "%s/501", queue_path) < (int)sizeof(entry));
    struct Task path_job = {.flags = WATCH, .path = watched};
    struct Child child = {0};
    struct Watch watch = {.fd = -1};
    int queue = kqueue();
    assert(queue >= 0);
    assert(bind_path(queue, watched, &watch) == 0 && !watch.present);
    assert(next_start(&path_job, &child, 0) == UINT64_MAX);
    create(watched);
    event(queue, &path_job, &child, &watch);
    unsigned calls = 0;
    launch(&path_job, &child, 0, &calls);
    assert(unlink(watched) == 0);
    event(queue, &path_job, &child, &watch);
    finished(&path_job, &child, false);
    launch(&path_job, &child, 10 * NS, &calls);
    assert(calls == 2);
    close(watch.fd);

    struct Task queue_job = {.flags = QUEUE, .path = queue_path, .throttle = 15};
    child = (struct Child){0};
    watch = (struct Watch){.fd = -1};
    assert(mkdir(queue_path, 0700) == 0);
    assert(bind_path(queue, queue_path, &watch) == 0 && watch.present);
    assert(!queue_nonempty(queue_path));
    create(entry);
    event(queue, &queue_job, &child, &watch);
    launch(&queue_job, &child, 0, &calls);
    finished(&queue_job, &child, false);
    assert(next_start(&queue_job, &child, NS) == 15 * NS);
    assert(unlink(entry) == 0);
    event(queue, &queue_job, &child, &watch);
    assert(next_start(&queue_job, &child, 15 * NS) == UINT64_MAX);
    close(watch.fd);
    close(queue);
}

int main(int argc, char *argv[])
{
    assert(argc >= 2);
    if (!strcmp(argv[1], "inventory"))
        inventory();
    else if (!strcmp(argv[1], "retry"))
        retry();
    else if (!strcmp(argv[1], "interval"))
        interval();
    else if (!strcmp(argv[1], "paths") && argc == 3)
        paths(argv[2]);
    else
        return EX_USAGE;
    return 0;
}
