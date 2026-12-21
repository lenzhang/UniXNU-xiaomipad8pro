// SPDX-License-Identifier: GPL-2.0-or-later
#include <bsm/audit.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <syslog.h>
#include <sysexits.h>
#include <time.h>
#include <unistd.h>

enum Scope { SYSTEM, AQUA, LOGINWINDOW };
enum Trigger { AT_LOAD = 1, ONLY_ONCE = 2, ALWAYS = 4, ON_FAILURE = 8, WATCH = 16, QUEUE = 32 };

struct Task {
    enum Scope scope;
    const char *label;
    const char *const *argv;
    unsigned flags;
    unsigned throttle;
    unsigned interval;
    const char *path;
    const char *payload;
    const char *environment;
    const char *output;
    const char *error;
};

struct Child {
    pid_t pid;
    uint64_t eligible;
    uint64_t tick;
    bool pending;
    bool queued;
    bool available;
    struct stat executable;
};

#include "tasks.h"

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define NS UINT64_C(1000000000)
#define PREFERENCES "/Library/Preferences/com.unixnu.piano.startup-disabled"
#define TRANSITION "/Library/Preferences/com.unixnu.piano.startup-transition"
#define MIGRATED "/Library/Preferences/com.unixnu.piano.startup-migrated"

static bool present(const char *directory, const char *label)
{
    char path[PATH_MAX];
    struct stat item;
    int length = snprintf(path, sizeof(path), "%s/%s.plist", directory, label);
    if (length < 0 || (size_t)length >= sizeof(path))
        return true;
    if (lstat(path, &item) == 0)
        return true;
    return errno != ENOENT && errno != ENOTDIR;
}

// The legacy definition owns the task whenever it is published. This is
// also the selection rule on a cold boot from an interrupted installation.
static bool legacy_owns(const struct Task *task)
{
    if (task->scope == SYSTEM)
        return present("/Library/LaunchDaemons", task->label);
    return present("/Library/LaunchAgents", task->label) ||
        (task->scope == AQUA && present("/Applications/PianoMonitor.app/Contents/Library/LaunchAgents", task->label));
}

static int wait_for_transition(void)
{
    char boot[64], pending[64];
    size_t size = sizeof(boot);
    if (sysctlbyname("kern.bootsessionuuid", boot, &size, NULL, 0) < 0)
        return errno;
    for (;;) {
        FILE *file = fopen(TRANSITION, "r");
        if (!file)
            return errno == ENOENT ? 0 : errno;
        bool read = fgets(pending, sizeof(pending), file) != NULL;
        int error = ferror(file) ? EIO : 0;
        fclose(file);
        if (!read)
            return error;
        pending[strcspn(pending, "\r\n")] = '\0';
        if (strcmp(pending, boot) != 0)
            return 0;
        sleep(1);
    }
}

static uint64_t next_start(const struct Task *task, struct Child *child, uint64_t now)
{
    if (task->interval && now >= child->tick) {
        if (!child->pid && now >= child->eligible)
            child->pending = true;
        uint64_t step = task->interval * NS;
        child->tick += (1 + (now - child->tick) / step) * step;
    }
    uint64_t next = task->interval ? child->tick : UINT64_MAX;
    if (!child->pid && (child->pending || child->queued) && child->eligible < next)
        next = child->eligible;
    return next;
}

static void started(const struct Task *task, struct Child *child, uint64_t now)
{
    child->pending = false;
    child->eligible = now + (task->throttle ? task->throttle : 10) * NS;
}

static void finished(const struct Task *task, struct Child *child, bool failed)
{
    child->pid = 0;
    if ((task->flags & ALWAYS) || ((task->flags & ON_FAILURE) && failed))
        child->pending = true;
}

static uint64_t uptime(void)
{
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static void task_log(const struct Task *task, int priority, const char *message, int number)
{
    syslog(priority, "%s: %s %d", task->label, message, number);
}

extern char **environ;

static int spawn_task(const struct Task *task, pid_t *pid)
{
    posix_spawnattr_t attrs;
    posix_spawn_file_actions_t actions;
    int rc = posix_spawnattr_init(&attrs);
    if (rc)
        return rc;
    rc = posix_spawn_file_actions_init(&actions);
    if (rc) {
        posix_spawnattr_destroy(&attrs);
        return rc;
    }

    sigset_t empty;
    sigemptyset(&empty);
    // Keep tasks in launchd's process group so launchd can clean up the whole
    // service if the supervisor itself dies before it can forward signals.
    rc = posix_spawnattr_setflags(&attrs, POSIX_SPAWN_SETSIGMASK);
    if (!rc)
        rc = posix_spawnattr_setsigmask(&attrs, &empty);
    if (!rc && task->output)
        rc = posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, task->output,
                                             O_CREAT | O_WRONLY | O_APPEND | O_NOFOLLOW, 0644);
    if (!rc && task->error)
        rc = posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, task->error,
                                             O_CREAT | O_WRONLY | O_APPEND | O_NOFOLLOW, 0644);

    char **env = environ;
    if (!rc && task->environment) {
        size_t count = 0;
        while (environ[count])
            count++;
        env = calloc(count + 2, sizeof(*env));
        if (!env) {
            rc = ENOMEM;
        } else {
            size_t key = (size_t)(strchr(task->environment, '=') - task->environment) + 1;
            size_t used = 0;
            for (size_t i = 0; i < count; i++) {
                if (strncmp(environ[i], task->environment, key))
                    env[used++] = environ[i];
            }
            env[used] = (char *)task->environment;
        }
    }
    if (!rc)
        rc = posix_spawn(pid, task->argv[0], &actions, &attrs, (char *const *)task->argv, env);
    if (env != environ)
        free(env);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attrs);
    return rc;
}

struct Watch {
    int fd;
    bool present;
};

static bool queue_nonempty(const char *path)
{
    DIR *directory = opendir(path);
    if (!directory)
        return false;
    struct dirent *entry;
    bool found = false;
    while ((entry = readdir(directory))) {
        if (strcmp(entry->d_name, ".") && strcmp(entry->d_name, "..")) {
            found = true;
            break;
        }
    }
    closedir(directory);
    return found;
}

// An absent path gets a watch on its closest existing ancestor. Rebinding
// also picks up an atomic replacement or re-creation of the watched inode.
static int bind_path(int queue, const char *path, struct Watch *watch)
{
    char candidate[PATH_MAX];
    if (strlcpy(candidate, path, sizeof(candidate)) >= sizeof(candidate)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    bool exact = true;
    int fd;
    while ((fd = open(candidate, O_EVTONLY | O_CLOEXEC)) < 0) {
        if (errno != ENOENT && errno != ENOTDIR)
            return -1;
        char *slash = strrchr(candidate, '/');
        if (!slash || !slash[1])
            return -1;
        slash[slash == candidate] = '\0';
        exact = false;
    }
    struct kevent change;
    EV_SET(&change, fd, EVFILT_VNODE, EV_ADD | EV_CLEAR,
           NOTE_WRITE | NOTE_EXTEND | NOTE_DELETE | NOTE_RENAME | NOTE_ATTRIB | NOTE_REVOKE, 0, watch);
    if (kevent(queue, &change, 1, NULL, 0, NULL) < 0) {
        close(fd);
        return -1;
    }
    if (watch->fd >= 0)
        close(watch->fd);
    watch->fd = fd;
    watch->present = exact;
    return 0;
}

static int path_event(int queue, const struct Task *task, struct Child *child, struct Watch *watch)
{
    bool was_present = watch->present;
    if (bind_path(queue, task->path, watch) < 0)
        return -1;
    if (task->flags & QUEUE)
        child->queued = queue_nonempty(task->path);
    if ((task->flags & WATCH) && (was_present || watch->present))
        child->pending = true;
    return 0;
}

static void read_disabled(bool disabled[COUNT(tasks)])
{
    FILE *file = fopen(PREFERENCES, "r");
    if (!file) {
        if (errno != ENOENT)
            syslog(LOG_WARNING, "cannot read %s: %m", PREFERENCES);
        return;
    }
    char *line = NULL;
    size_t capacity = 0;
    while (getline(&line, &capacity, file) >= 0) {
        line[strcspn(line, "\r\n")] = '\0';
        for (size_t i = 0; i < COUNT(tasks); i++) {
            if (!strcmp(line, tasks[i].label))
                disabled[i] = true;
        }
    }
    free(line);
    fclose(file);
}

static int read_migrated(enum Scope scope, bool disabled[COUNT(tasks)])
{
    FILE *file = fopen(MIGRATED, "r");
    if (!file)
        return errno == ENOENT ? 0 : errno;
    char domain[32];
    if (scope == SYSTEM)
        strlcpy(domain, "system", sizeof(domain));
    else
        snprintf(domain, sizeof(domain), "gui/%u", scope == LOGINWINDOW ? 0 : getuid());
    char *line = NULL;
    size_t capacity = 0;
    while (getline(&line, &capacity, file) >= 0) {
        char *cursor = line;
        const char *entry_domain = strsep(&cursor, " ");
        const char *label = strsep(&cursor, " ");
        const char *state = strsep(&cursor, " \t\r\n");
        if (!label || !state || strcmp(entry_domain, domain) ||
            (strcmp(state, "disabled") && strcmp(state, "default-off") &&
             strcmp(state, "pending") && strcmp(state, "unregistered")))
            continue;
        for (size_t i = 0; i < COUNT(tasks); i++) {
            if (!strcmp(label, tasks[i].label))
                disabled[i] = true;
        }
    }
    int result = ferror(file) ? EIO : 0;
    free(line);
    fclose(file);
    return result;
}

// A one-shot remains consumed for its boot or Aqua audit session when the
// supervisor restarts. An explicit install refresh may run a changed payload.
static int session_directory(enum Scope scope, char *identity, size_t capacity)
{
    size_t size = capacity;
    if (sysctlbyname("kern.bootsessionuuid", identity, &size, NULL, 0) < 0)
        return -1;
    char directory[PATH_MAX] = "/private/var/run/piano-startup";
    if (scope == AQUA) {
        struct auditinfo_addr audit;
        if (getaudit_addr(&audit, sizeof(audit)) < 0)
            return -1;
        size_t length = strlen(identity);
        int count = snprintf(identity + length, capacity - length, ":%d", audit.ai_asid);
        size_t base = confstr(_CS_DARWIN_USER_TEMP_DIR, directory, sizeof(directory));
        if (!base || base > sizeof(directory) || count < 0 || (size_t)count >= capacity - length ||
            strlcat(directory, "/piano-startup", sizeof(directory)) >= sizeof(directory)) {
            errno = ENAMETOOLONG;
            return -1;
        }
    }
    if (mkdir(directory, 0700) < 0 && errno != EEXIST)
        return -1;
    int fd = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return -1;
    struct stat info;
    if (fstat(fd, &info) < 0 || info.st_uid != geteuid() || (info.st_mode & 0022)) {
        close(fd);
        errno = EACCES;
        return -1;
    }
    return fd;
}

static void launch_key(char key[128], const char *session, const struct Child *child)
{
    const struct stat *exe = &child->executable;
    snprintf(key, 128, "%s:%llu:%lld:%ld", session, (unsigned long long)exe->st_ino,
             (long long)exe->st_mtimespec.tv_sec, exe->st_mtimespec.tv_nsec);
}

static bool already_started(int directory, const char *session, const struct Task *task, const struct Child *child)
{
    if (directory < 0)
        return false;
    int fd = openat(directory, task->label, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return false;
    char key[128], buffer[128];
    launch_key(key, session, child);
    ssize_t size = read(fd, buffer, sizeof(buffer));
    close(fd);
    return size == (ssize_t)strlen(key) && !memcmp(buffer, key, (size_t)size);
}

static void mark_started(int directory, const char *session, const struct Task *task, const struct Child *child)
{
    if (directory < 0)
        return;
    int fd = openat(directory, task->label, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    char key[128];
    launch_key(key, session, child);
    ssize_t size = fd < 0 ? -1 : write(fd, key, strlen(key));
    if (size != (ssize_t)strlen(key))
        task_log(task, LOG_WARNING, "could not record session launch, errno", errno);
    if (fd >= 0)
        close(fd);
}

static void reap(const struct Task *task, struct Child *child, bool stopping)
{
    if (!child->pid)
        return;
    int status;
    if (waitpid(child->pid, &status, WNOHANG) <= 0)
        return;
    bool failed = !WIFEXITED(status) || WEXITSTATUS(status) != 0;
    task_log(task, failed && !stopping ? LOG_WARNING : LOG_INFO,
             WIFEXITED(status) ? "exited" : "terminated by signal",
             WIFEXITED(status) ? WEXITSTATUS(status) : WTERMSIG(status));
    finished(task, child, failed);
}

static void refresh(const struct Task *task, struct Child *child, bool initialize)
{
    const char *program = task->payload ? task->payload : task->argv[0];
    struct stat latest = {0};
    if (stat(program, &latest) < 0) {
        // Reduced kit profiles omit their helpers. If a live layer removes
        // one, stop it and leave the other helpers running.
        if (errno == ENOENT || errno == ENOTDIR) {
            child->available = false;
            if (child->pid)
                kill(child->pid, SIGTERM);
        } else if (initialize) {
            child->available = true;
        }
        return;
    }
    const struct stat *previous = &child->executable;
    bool changed = !child->available || latest.st_dev != previous->st_dev || latest.st_ino != previous->st_ino ||
        latest.st_mtimespec.tv_sec != previous->st_mtimespec.tv_sec ||
        latest.st_mtimespec.tv_nsec != previous->st_mtimespec.tv_nsec;
    child->available = true;
    child->executable = latest;
    if (!initialize && changed) {
        // The installer used to kick only the job whose file changed. A new
        // payload gets that same run without restarting any neighboring task.
        if (child->pid)
            kill(child->pid, SIGTERM);
        child->pending = (task->flags & AT_LOAD) != 0;
        child->eligible = 0;
    }
}

static bool run_once(const struct Task *task)
{
    return (task->flags & AT_LOAD) && !(task->flags & (ALWAYS | ON_FAILURE)) && !task->interval;
}

static int supervise(enum Scope scope)
{
    int queue = kqueue();
    if (queue < 0 || fcntl(queue, F_SETFD, FD_CLOEXEC) < 0)
        return errno;
    struct kevent changes[4];
    EV_SET(&changes[0], SIGCHLD, EVFILT_SIGNAL, EV_ADD, 0, 0, NULL);
    EV_SET(&changes[1], SIGINT, EVFILT_SIGNAL, EV_ADD, 0, 0, NULL);
    EV_SET(&changes[2], SIGTERM, EVFILT_SIGNAL, EV_ADD, 0, 0, NULL);
    EV_SET(&changes[3], SIGUSR1, EVFILT_SIGNAL, EV_ADD, 0, 0, NULL);
    sigset_t blocked;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGCHLD);
    sigaddset(&blocked, SIGINT);
    sigaddset(&blocked, SIGTERM);
    sigaddset(&blocked, SIGUSR1);
    if (sigprocmask(SIG_BLOCK, &blocked, NULL) < 0 ||
        kevent(queue, changes, (int)COUNT(changes), NULL, 0, NULL) < 0)
        return errno;

    bool enabled[COUNT(tasks)] = {false};
    bool disabled[COUNT(tasks)] = {false};
    struct Child children[COUNT(tasks)] = {0};
    struct Watch watches[COUNT(tasks)] = {0};
    char session[64] = "";
    int directory = scope == LOGINWINDOW ? -1 : session_directory(scope, session, sizeof(session));
    if (scope != LOGINWINDOW && directory < 0)
        syslog(LOG_WARNING, "cannot open session task state: %m");
    read_disabled(disabled);
    int migration_error = read_migrated(scope, disabled);
    if (migration_error)
        return migration_error;
    uint64_t now = uptime();
    for (size_t i = 0; i < COUNT(tasks); i++) {
        const struct Task *task = &tasks[i];
        if (task->scope != scope || legacy_owns(task))
            continue;
        if (disabled[i]) {
            syslog(LOG_NOTICE, "%s: disabled by startup preferences", task->label);
            continue;
        }
        enabled[i] = true;
        refresh(task, &children[i], true);
        children[i].pending = (task->flags & AT_LOAD) &&
            (!run_once(task) || !already_started(directory, session, task, &children[i]));
        children[i].tick = now + task->interval * NS;
        watches[i].fd = -1;
        if (task->path) {
            if (bind_path(queue, task->path, &watches[i]) < 0)
                return errno;
            children[i].queued = (task->flags & QUEUE) && queue_nonempty(task->path);
        }
    }

    bool stopping = false;
    uint64_t stop = UINT64_MAX;
    int result = 0;
    for (;;) {
        now = uptime();
        uint64_t next = stop;
        bool active = false;
        for (size_t i = 0; i < COUNT(tasks); i++) {
            if (!enabled[i])
                continue;
            const struct Task *task = &tasks[i];
            struct Child *child = &children[i];
            // Resolve interval ticks against the child's pre-reap state.
            bool dispatch = !stopping && child->available;
            uint64_t due = dispatch ? next_start(task, child, now) : UINT64_MAX;
            reap(task, child, stopping);
            if (child->queued && !child->pid && due <= now) {
                child->queued = queue_nonempty(task->path);
                due = next_start(task, child, now);
            }
            if (dispatch && due <= now && !child->pid) {
                started(task, child, now);
                int rc = spawn_task(task, &child->pid);
                if (rc) {
                    task_log(task, LOG_ERR, "spawn error", rc);
                    finished(task, child, true);
                } else {
                    if (run_once(task))
                        mark_started(directory, session, task, child);
                    task_log(task, LOG_INFO, "started pid", child->pid);
                }
            }
            if (dispatch) {
                due = next_start(task, child, now);
                if (due < next)
                    next = due;
            } else if (stopping && child->pid) {
                active = true;
                if (now >= stop)
                    kill(child->pid, SIGKILL);
            }
        }
        if (stopping && (!active || now >= stop))
            return result;
        struct timespec timeout;
        if (next != UINT64_MAX) {
            uint64_t wait = next > now ? next - now : 0;
            timeout = (struct timespec){.tv_sec = (time_t)(wait / NS), .tv_nsec = (long)(wait % NS)};
        }
        struct kevent event;
        int count = kevent(queue, NULL, 0, &event, 1, next == UINT64_MAX ? NULL : &timeout);
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0 || (count && (event.flags & EV_ERROR))) {
            result = count < 0 ? errno : (int)event.data;
        } else if (count && !stopping && event.filter == EVFILT_VNODE) {
            struct Watch *watch = event.udata;
            size_t i = (size_t)(watch - watches);
            if ((uintptr_t)watch->fd == event.ident &&
                path_event(queue, &tasks[i], &children[i], watch) < 0)
                result = errno;
        } else if (count && !stopping && event.filter == EVFILT_SIGNAL && event.ident == SIGUSR1) {
            for (size_t i = 0; i < COUNT(tasks); i++) {
                if (enabled[i])
                    refresh(&tasks[i], &children[i], false);
            }
        }
        if (!stopping && (result || (count > 0 && event.filter == EVFILT_SIGNAL &&
                                    (event.ident == SIGINT || event.ident == SIGTERM)))) {
            stopping = true;
            // In normal shutdown launchd applies the same default stop
            // deadline to the inherited group as on the original jobs.
            if (result)
                stop = uptime() + 5 * NS;
            for (size_t i = 0; i < COUNT(tasks); i++) {
                if (children[i].pid)
                    kill(children[i].pid, SIGTERM);
            }
        }
    }
}

int main(int argc, char *argv[])
{
    const char *const names[] = {"system", "aqua", "loginwindow"};
    // Internal installer operations. A replacement bundle is prepared and
    // checked at its sibling path before exchanging the directory entries.
    if (argc == 3 && !strcmp(argv[1], "sync-volume")) {
        if (sync_volume_np(argv[2], SYNC_VOLUME_FULLSYNC | SYNC_VOLUME_WAIT) == 0)
            return EXIT_SUCCESS;
        perror("sync_volume_np");
        return EXIT_FAILURE;
    }
    if (argc == 4 && !strcmp(argv[1], "exchange")) {
        if (renamex_np(argv[2], argv[3], RENAME_SWAP) == 0)
            return EXIT_SUCCESS;
        perror("renamex_np");
        return EXIT_FAILURE;
    }
    if (argc != 2)
        return EX_USAGE;
    for (size_t i = 0; i < COUNT(names); i++) {
        if (!strcmp(names[i], argv[1])) {
            openlog("PianoSupport", LOG_PID, LOG_DAEMON);
            int rc = wait_for_transition();
            if (!rc)
                rc = supervise((enum Scope)i);
            if (rc)
                syslog(LOG_ERR, "%s supervisor: %s", names[i], strerror(rc));
            return rc ? EXIT_FAILURE : EXIT_SUCCESS;
        }
    }
    return EX_USAGE;
}
