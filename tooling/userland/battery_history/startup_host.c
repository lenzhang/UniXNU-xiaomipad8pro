// SPDX-License-Identifier: GPL-2.0-or-later
// Run just the installed history task, rooted in the fixture. Never enter
// PianoHelper's supervisor or start any of its other children.
#define main helper_main
#include "PianoHelper.c"
#undef main
#include <assert.h>

int main(int argc, char **argv)
{
    assert(argc == 2);
    for (size_t i = 0; i < COUNT(tasks); ++i) {
        struct Task task = tasks[i];
        if (strcmp(task.label, "com.unixnu.piano-battery-history")) continue;
        assert(task.scope == SYSTEM && run_once(&task));
        assert(!strcmp(task.argv[0], "/usr/local/libexec/piano-battery-history") && !task.argv[1]);
        assert(!task.output && !task.error && !task.environment);
        const char *args[] = {argv[1], NULL};
        task.argv = args;
        struct Child child = {.pending = true};
        started(&task, &child, uptime());
        int status;
        assert(spawn_task(&task, &child.pid) == 0);
        assert(waitpid(child.pid, &status, 0) == child.pid && WIFEXITED(status));
        finished(&task, &child, WEXITSTATUS(status) != 0);
        // A rejected launchctl operation must not cause a background loop.
        assert(next_start(&child) == UINT64_MAX);
        return WEXITSTATUS(status);
    }
    fprintf(stderr, "no battery history task\n");
    return 1;
}
