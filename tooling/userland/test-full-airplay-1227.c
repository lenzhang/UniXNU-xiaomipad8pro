// SPDX-License-Identifier: GPL-2.0-or-later
// Run only the AirPlay task, with its executable relocated under the test root.
#define main helper_main
#include "startup-jobs/PianoHelper.c"
#undef main
#include <assert.h>

int main(int argc, char **argv)
{
    assert(argc == 2 || argc == 3);
    const struct Task *row = NULL;
    for (size_t i = 0; i < COUNT(tasks); i++)
        if (!strcmp(tasks[i].label, "com.unixnu.piano-airplay-420"))
            row = &tasks[i];
    assert(row && row->scope == SYSTEM && run_once(row) && (row->flags & ONLY_ONCE));
    assert(!strcmp(row->argv[0], "/usr/local/libexec/piano-airplay-420") && !row->argv[1]);
    struct Task task = *row;
    const char *args[] = {argv[1], NULL};
    task.argv = args;
    struct Child child = {0};
    struct Watch watch = {.fd = -1};
    uint64_t now = uptime();
    watch_program(-1, &task, &child, &watch, true, now);
    assert(child.available);
    child.pending = (task.flags & AT_LOAD) != 0;
    if (argc == 3) {
        // A completed task gets the SIGUSR1 refresh after the installer replaces its payload.
        child.pending = false;
        assert(rename(argv[2], argv[1]) == 0);
        watch_program(-1, &task, &child, &watch, false, now);
    }
    assert(next_start(&child) <= now);
    started(&task, &child, now);
    assert(spawn_task(&task, &child.pid) == 0);
    int status;
    assert(waitpid(child.pid, &status, 0) == child.pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    finished(&task, &child, false);
    assert(next_start(&child) == UINT64_MAX);
    return 0;
}
