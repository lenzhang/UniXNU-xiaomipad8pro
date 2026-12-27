// SPDX-License-Identifier: GPL-2.0-or-later
// PianoHelper: Piano's one system service and its one desktop-session helper (docs/startup-jobs.md).
//   PianoHelper system     launchd job com.unixnu.piano-system: root, from launchd's early system scan on
//   PianoHelper session    launchd job com.unixnu.piano-session: the login window (uid 0) or one user's desktop (Aqua)
//   PianoHelper tasks UID  read only: every task and whether it runs for that account
// Each row of tasks.h is a child process. This process only starts, reaps, restarts and stops children, so a task that hangs or
// crashes takes nothing else with it; if this process dies, launchd ends its process group and starts it again.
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
enum Trigger {
    AT_LOAD = 1,
    ONLY_ONCE = 2,
    ALWAYS = 4,
    ON_FAILURE = 8,
    QUEUE = 16,      // runs while the directory `path` has entries
    BOOT_ONLY = 32,  // a changed payload waits for the next boot
    RELAY = 64,      // serves the plist's Mach service through relay.h
    SUPERVISED = 128 // the earlier PianoSupport supervisor ran it: its plist on disk still owns the task
};

struct Task {
    enum Scope scope;
    const char *label;
    const char *const *argv;
    unsigned flags;
    unsigned throttle;    // seconds between two starts, 0 = adaptive
    unsigned stop;        // seconds from SIGTERM to SIGKILL, 0 = 15
    const char *path;
    const char *payload;
    const char *environment;
    const char *output;
    const char *error;
    const char *legacy;   // an earlier definition that owns the task while it exists, beside the ones named after the label
};

struct Child {
    pid_t pid;
    uint64_t eligible;
    uint64_t delay;
    uint64_t kill_at;     // SIGTERM was sent: SIGKILL is due then (0 = not stopping)
    bool pending;
    bool queued;
    bool available;
    struct stat executable;
    struct stat ran;      // the program the running child was started from
};

#include "tasks.h"
#include "relay.h"

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define NS UINT64_C(1000000000)
#define PREFERENCES "/Library/Preferences/com.unixnu.piano.startup-disabled"
#define MIGRATED "/Library/Preferences/com.unixnu.piano.startup-migrated"

#define VIEW "/private/var/ngpu/app-library"

static bool exists(const char *path)
{
    struct stat item;
    return lstat(path, &item) == 0 || (errno != ENOENT && errno != ENOTDIR);
}

static bool present(const char *directory, const char *label, const char *suffix)
{
    char path[PATH_MAX];
    int length = snprintf(path, sizeof(path), "%s/%s%s.plist", directory, label, suffix);
    return length < 0 || (size_t)length >= sizeof(path) || exists(path);
}

// An earlier definition owns its task whenever its plist is on disk: the PianoSupport supervisor's, the task's own in /Library or in
// Piano Monitor's bundle, or the one-job-per-task layout's. A boot from an interrupted installation or rollback therefore runs each task once.
static bool legacy_owns(const struct Task *task)
{
    static const char *const supervisor[] = {
        "/Library/LaunchDaemons/com.unixnu.piano-system-support.plist",
        "/Library/LaunchAgents/com.unixnu.piano-session-support.plist",
        "/Library/LaunchAgents/com.unixnu.piano-loginwindow-support.plist"};
    const bool system = task->scope == SYSTEM;
    return ((task->flags & SUPERVISED) && exists(supervisor[task->scope])) || (task->legacy && exists(task->legacy)) ||
        present(system ? "/Library/LaunchDaemons" : "/Library/LaunchAgents", task->label, "") ||
        present(system ? VIEW "/LaunchDaemons" : VIEW "/LaunchAgents", task->label, "") ||
        (task->scope == AQUA && (present(VIEW "/LaunchAgents", task->label, "-aqua") ||
                                 present("/Applications/PianoMonitor.app/Contents/Library/LaunchAgents", task->label, "")));
}

static uint64_t next_start(const struct Child *child)
{
    return !child->pid && (child->pending || child->queued) ? child->eligible : UINT64_MAX;
}

static uint64_t uptime(void)
{
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static void task_log(const struct Task *task, int priority, const char *message, int number)
{
    syslog(priority, "%s: %s %d", task->label, message, number);
}

static void stop_child(const struct Task *task, struct Child *child, uint64_t now)
{
    if (!child->pid || child->kill_at)
        return;
    kill(child->pid, SIGTERM);
    child->kill_at = now + (task->stop ? task->stop : 15) * NS;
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
    int fd;
    while ((fd = open(candidate, O_EVTONLY | O_CLOEXEC)) < 0) {
        if (errno != ENOENT && errno != ENOTDIR)
            return -1;
        char *slash = strrchr(candidate, '/');
        if (!slash || !slash[1])
            return -1;
        slash[slash == candidate] = '\0';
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
    return 0;
}

static int path_event(int queue, const struct Task *task, struct Child *child, struct Watch *watch)
{
    if (bind_path(queue, task->path, watch) < 0)
        return -1;
    child->queued = queue_nonempty(task->path);
    return 0;
}

#include "PianoSupport.c"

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

static int read_migrated(enum Scope scope, uid_t uid, bool disabled[COUNT(tasks)])
{
    FILE *file = fopen(MIGRATED, "r");
    if (!file)
        return errno == ENOENT ? 0 : errno;
    char domain[32];
    if (scope == SYSTEM)
        strlcpy(domain, "system", sizeof(domain));
    else
        snprintf(domain, sizeof(domain), "gui/%u", scope == LOGINWINDOW ? 0 : uid);
    char *line = NULL;
    size_t capacity = 0;
    while (getline(&line, &capacity, file) >= 0) {
        char *cursor;
        const char *entry_domain = strtok_r(line, " \t", &cursor);
        const char *label = strtok_r(NULL, " \t", &cursor);
        const char *state = strtok_r(NULL, " \t\r\n", &cursor);
        if (!label || !state || strcmp(entry_domain, domain) || !migrated_opt_out(state))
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

// A one-shot that finished stays finished for its boot or Aqua audit session when the helper restarts; one that was cut off runs
// again. An explicit install refresh may run a changed payload.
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

static void launch_key(char key[128], const char *session, const struct Task *task, const struct stat *exe)
{
    if (task->flags & BOOT_ONLY) {
        strlcpy(key, session, 128);
        return;
    }
    snprintf(key, 128, "%s:%llu:%lld:%ld", session, (unsigned long long)exe->st_ino,
             (long long)exe->st_mtimespec.tv_sec, exe->st_mtimespec.tv_nsec);
}

static bool already_finished(int directory, const char *session, const struct Task *task, const struct Child *child)
{
    if (directory < 0)
        return false;
    int fd = openat(directory, task->label, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return false;
    char key[128], buffer[128];
    launch_key(key, session, task, &child->executable);
    ssize_t size = read(fd, buffer, sizeof(buffer));
    close(fd);
    return size == (ssize_t)strlen(key) && !memcmp(buffer, key, (size_t)size);
}

static void mark_finished(int directory, const char *session, const struct Task *task, const struct Child *child)
{
    if (directory < 0)
        return;
    int fd = openat(directory, task->label, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    char key[128];
    launch_key(key, session, task, &child->ran);
    ssize_t size = fd < 0 ? -1 : write(fd, key, strlen(key));
    if (size != (ssize_t)strlen(key))
        task_log(task, LOG_WARNING, "could not record that it finished, errno", errno);
    if (fd >= 0)
        close(fd);
}

static bool run_once(const struct Task *task)
{
    return (task->flags & AT_LOAD) && !(task->flags & (ALWAYS | ON_FAILURE));
}

static void reap(int directory, const char *session, const struct Task *task, struct Child *child, bool stopping)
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
    if (run_once(task) && !failed && !child->kill_at)
        mark_finished(directory, session, task, child);
    finished(task, child, failed);
}

static void refresh(const struct Task *task, struct Child *child, bool initialize, uint64_t now)
{
    const char *program = task->payload ? task->payload : task->argv[0];
    struct stat latest = {0};
    if (stat(program, &latest) < 0) {
        // A reduced kit, or a new Data store before its first installation, has no payload for some rows. If an update
        // removes one, stop it and leave the others running.
        if (errno == ENOENT || errno == ENOTDIR) {
            child->available = false;
            stop_child(task, child, now);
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
    if (!initialize && changed && !(task->flags & BOOT_ONLY)) {
        // Only the task whose payload changed runs again; its neighbors are left alone.
        stop_child(task, child, now);
        child->pending = (task->flags & AT_LOAD) != 0;
        ready(child);
    }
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
    int migration_error = read_migrated(scope, getuid(), disabled);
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
        watches[i].fd = -1;
        watch_program(queue, task, &children[i], &watches[i], true, now);
        children[i].pending = (task->flags & AT_LOAD) != 0;
        if (task->flags & RELAY)
            relay_start();
        if (task->flags & QUEUE)
            watch_login(queue);
    }

    bool stopping = false;
    int result = 0;
    for (;;) {
        now = uptime();
        uint64_t next = UINT64_MAX;
        bool active = false;
        for (size_t i = 0; i < COUNT(tasks); i++) {
            if (!enabled[i])
                continue;
            const struct Task *task = &tasks[i];
            struct Child *child = &children[i];
            reap(directory, session, task, child, stopping);
            if (child->pid && child->kill_at && now >= child->kill_at) {
                task_log(task, LOG_WARNING, "did not stop in time, killed pid", child->pid);
                kill(child->pid, SIGKILL);
                child->kill_at = UINT64_MAX;
            }
            if (child->queued && !child->pid)
                child->queued = queue_nonempty(task->path);
            if (!stopping && child->available && next_start(child) <= now) {
                // A missing binary may have reappeared unchanged since helper startup.
                if (run_once(task) && already_finished(directory, session, task, child)) {
                    child->pending = false;
                    continue;
                }
                started(task, child, now);
                child->ran = child->executable;
                int rc = spawn_task(task, &child->pid);
                if (rc) {
                    task_log(task, LOG_ERR, "spawn error", rc);
                    finished(task, child, true);
                    if (task->flags & AT_LOAD)
                        child->pending = true;  // a failed spawn never ran the task
                    if (rc == ENOENT || rc == ENOTDIR)
                        watch_program(queue, task, child, &watches[i], false, now);
                } else {
                    task_log(task, LOG_INFO, "started pid", child->pid);
                }
            }
            active |= child->pid != 0;
            uint64_t due = child->pid ? (child->kill_at ? child->kill_at : UINT64_MAX)
                : !stopping && child->available ? next_start(child) : UINT64_MAX;
            if (due < next)
                next = due;
        }
        if (stopping && !active)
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
            if (stopping)
                return errno;
            result = count < 0 ? errno : (int)event.data;
        } else if (count && !stopping && event.filter == EVFILT_VNODE) {
            struct Watch *watch = event.udata;
            size_t i = (size_t)(watch - watches);
            if ((uintptr_t)watch->fd != event.ident)
                continue;
            if (!children[i].available)
                watch_program(queue, &tasks[i], &children[i], watch, false, uptime());
            else if (path_event(queue, &tasks[i], &children[i], watch) < 0)
                result = errno;
            else
                ready(&children[i]);
        } else if (count && !stopping && event.filter == EVFILT_USER) {
            for (size_t i = 0; i < COUNT(tasks); i++)
                if (enabled[i] && (tasks[i].flags & QUEUE))
                    wake_queue(&tasks[i], &children[i]);
        } else if (count && !stopping && event.filter == EVFILT_SIGNAL && event.ident == SIGUSR1) {
            for (size_t i = 0; i < COUNT(tasks); i++) {
                if (enabled[i])
                    watch_program(queue, &tasks[i], &children[i], &watches[i], false, uptime());
            }
        }
        if (!stopping && (result || (count > 0 && event.filter == EVFILT_SIGNAL &&
                                    (event.ident == SIGINT || event.ident == SIGTERM)))) {
            stopping = true;
            for (size_t i = 0; i < COUNT(tasks); i++)
                stop_child(&tasks[i], &children[i], uptime());
        }
    }
}

// What install.sh --check and the regress row read: one line per task, "SCOPE LABEL on|off|absent|earlier-definition".
static int list_tasks(uid_t uid)
{
    static const char *const scopes[] = {"system", "aqua", "loginwindow"};
    bool off[COUNT(tasks)] = {false};
    read_disabled(off);
    for (int scope = SYSTEM; scope <= LOGINWINDOW; scope++) {
        bool disabled[COUNT(tasks)];
        memcpy(disabled, off, sizeof(disabled));
        int error = read_migrated((enum Scope)scope, uid, disabled);
        if (error)
            return error;
        for (size_t i = 0; i < COUNT(tasks); i++) {
            const struct Task *task = &tasks[i];
            if ((int)task->scope != scope)
                continue;
            printf("%s %s %s\n", scopes[scope], task->label, legacy_owns(task) ? "earlier-definition" : disabled[i] ? "off"
                   : exists(task->payload ? task->payload : task->argv[0]) ? "on" : "absent");
        }
    }
    return 0;
}

int main(int argc, char *argv[])
{
    // The installer's full flush of the volume between two steps of a layout change.
    if (argc == 3 && !strcmp(argv[1], "sync-volume")) {
        if (sync_volume_np(argv[2], SYNC_VOLUME_FULLSYNC | SYNC_VOLUME_WAIT) == 0)
            return EXIT_SUCCESS;
        perror("sync_volume_np");
        return EXIT_FAILURE;
    }
    if (argc == 3 && !strcmp(argv[1], "tasks")) {
        int rc = list_tasks((uid_t)strtoul(argv[2], NULL, 10));
        if (rc)
            fprintf(stderr, "PianoHelper: %s\n", strerror(rc));
        return rc ? EXIT_FAILURE : EXIT_SUCCESS;
    }
    enum Scope scope;
    if (argc == 2 && !strcmp(argv[1], "system"))
        scope = SYSTEM;
    else if (argc == 2 && !strcmp(argv[1], "session"))
        scope = getuid() == 0 ? LOGINWINDOW : AQUA;
    else
        return EX_USAGE;
    openlog("PianoHelper", LOG_PID, LOG_DAEMON);
    int rc = supervise(scope);
    if (rc)
        syslog(LOG_ERR, "%s: %s", argv[1], strerror(rc));
    return rc ? EXIT_FAILURE : EXIT_SUCCESS;
}
