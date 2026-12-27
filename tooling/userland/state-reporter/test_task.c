// SPDX-License-Identifier: GPL-2.0-or-later
// Host only. Exercise PianoHelper's real system task, substituting the
// fixture executable path and a private directory for completion receipts.
#include <assert.h>
#include <syslog.h>
static void quiet(int priority, const char *msg, ...) { (void)priority; (void)msg; }
#define syslog quiet
#define main helper_main
#include "PianoHelper.c"
#undef main
#undef syslog

int main(int argc, char **argv)
{
    assert(argc == 2);
    const struct Task *row = NULL;
    for (size_t i = 0; i < COUNT(tasks); ++i) {
        if (!strcmp(tasks[i].label, "com.unixnu.piano-state")) {
            assert(!row);
            row = &tasks[i];
        }
    }
    if (!row) {
        fputs("PianoHelper has no reporter task\n", stderr);
        return 1;
    }
    assert(row->scope == SYSTEM && row->flags == AT_LOAD && !row->payload);
    assert(!strcmp(row->argv[0], "/usr/local/libexec/piano-state") && !row->argv[1]);
    assert(!row->output && !row->error && !row->environment);
    struct Task task = *row;
    task.argv = (const char *const[]){argv[1], NULL};
    int directory = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    assert(directory >= 0);
    struct Child child = {.pending = true};
    refresh(&task, &child, true, uptime());
    assert(child.available && next_start(&child) <= uptime() && run_once(&task));
    assert(!already_finished(directory, "boot", &task, &child));
    started(&task, &child, uptime());
    child.ran = child.executable;
    assert(!spawn_task(&task, &child.pid));
    siginfo_t info = {0};
    assert(!waitid(P_PID, child.pid, &info, WEXITED | WNOWAIT));
    reap(directory, "boot", &task, &child, false);
    assert(!child.pid && next_start(&child) == UINT64_MAX);
    if (info.si_code != CLD_EXITED || info.si_status != 0) {
        assert(!already_finished(directory, "boot", &task, &child));
        close(directory);
        return info.si_code == CLD_EXITED ? info.si_status : 1;
    }
    assert(already_finished(directory, "boot", &task, &child));
    assert(!already_finished(directory, "next-boot", &task, &child));
    close(directory);
    return 0;
}
