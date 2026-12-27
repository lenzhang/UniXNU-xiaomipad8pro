// SPDX-License-Identifier: GPL-2.0-or-later
// Scheduling policy included by PianoHelper.c. This is part of the two
// helpers. Only PianoHelper has a launchd job.
#include <notify.h>

// Earlier kits wrote default-off and unregistered even without a user
// choice. Only launchd disable and pending Login Items approval opt out.
static bool migrated_opt_out(const char *state)
{
    return !strcmp(state, "disabled") || !strcmp(state, "pending");
}

static void ready(struct Child *child)
{
    child->delay = 0;
    child->eligible = 0;
}

static void started(const struct Task *task, struct Child *child, uint64_t now)
{
    child->pending = false;
    // No notification exists for every failure inside a child. Space out
    // consecutive short attempts (1, 2, 3 ... seconds), with no last try.
    // Runtime counts toward the delay. A readiness event clears it.
    child->delay = task->throttle ? task->throttle * NS : child->delay + NS;
    child->eligible = now + child->delay;
}

static void finished(const struct Task *task, struct Child *child, bool failed)
{
    child->pid = 0;
    child->kill_at = 0;
    if (uptime() >= child->eligible)
        child->delay = 0;
    if ((task->flags & ALWAYS) || (failed && (task->flags & (ON_FAILURE | ONLY_ONCE))))
        child->pending = true;
}

// The queue worker checks each account's gui domain. A successful exit
// can leave work for a user who hasn't logged in yet. Wake on the same
// event as boot-quiet, including when login races a worker already running.
// Only the kqueue thread changes children. A lost notification is harmless.
static void watch_login(int queue)
{
    struct kevent change;
    EV_SET(&change, 0, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, NULL);
    int token;
    if (kevent(queue, &change, 1, NULL, 0, NULL) < 0 ||
        notify_register_dispatch("com.unixnu.piano.slim.session", &token,
                                 dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^(int unused) {
            (void)unused;
            struct kevent wake;
            EV_SET(&wake, 0, EVFILT_USER, 0, NOTE_TRIGGER, 0, NULL);
            kevent(queue, &wake, 1, NULL, 0, NULL);
        }) != NOTIFY_STATUS_OK)
        syslog(LOG_WARNING, "login notification unavailable, retrying pending requests by timer");
}

static void refresh(const struct Task *, struct Child *, bool, uint64_t);

static void wake_queue(const struct Task *task, struct Child *child)
{
    child->queued = queue_nonempty(task->path);
    ready(child);
}

// Use the queue watch slot for a missing executable until it appears.
// Bind before the second stat to cover arrival between the check and arm.
// Never poll an absent optional unit, or reload an installed program on
// unrelated directory activity. The installer owns live replacements.
static void watch_program(int queue, const struct Task *task, struct Child *child, struct Watch *watch,
                          bool initialize, uint64_t now)
{
    refresh(task, child, initialize, now);
    if (!child->available && !(task->flags & BOOT_ONLY)) {
        if (bind_path(queue, task->payload ? task->payload : task->argv[0], watch) < 0)
            task_log(task, LOG_WARNING, "cannot watch missing program, errno", errno);
        refresh(task, child, initialize, now);
    }
    if (!child->available)
        return;
    if (task->path) {
        if (path_event(queue, task, child, watch) < 0) {
            task_log(task, LOG_WARNING, "cannot watch queue, errno", errno);
            child->queued = queue_nonempty(task->path);
        }
    } else if (watch->fd >= 0) {
        close(watch->fd);
        watch->fd = -1;
    }
}
