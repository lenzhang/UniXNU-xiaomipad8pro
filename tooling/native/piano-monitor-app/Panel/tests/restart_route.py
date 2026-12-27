# SPDX-License-Identifier: GPL-2.0-or-later
"""Compile just the power-service restart function with file-free, process-free stand-ins."""
from pathlib import Path
import subprocess
import sys

source = Path(__file__).resolve().parents[3] / "piano-power-settings"
daemon = (source / "piano-power-settings.c").read_text()
start = daemon.index("static int restart_now(")
end = daemon.index("\n}", start) + 2
program = r'''
#include "PowerSettingsModel.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
static int armed, launches, reject, launchError;
static const char *gSysctlDir;
static char **environ;
static int sysctl_set(const char *key, int value) {
    assert(!strcmp(key, "machdep.piano_next_fastboot"));
    if (reject) return EPERM;
    armed = value;
    return 0;
}
static int mock_launch(pid_t *pid, const char *path, void *a, void *b, char *const argv[], char **env) {
    assert(!strcmp(path, "/sbin/shutdown"));
    assert(!strcmp(argv[1], "-r") && !strcmp(argv[2], "now") && !argv[3]);
    launches++;
    return launchError;
}
#define posix_spawn mock_launch
#define say(...) ((void)0)
''' + daemon[start:end] + r'''
int main(void) {
    struct ps_request r;
    assert(ps_request_parse("restart-fastboot", NULL, NULL, &r) == PS_REQ_OK);
    assert(r.op == PS_OP_RESTART_FASTBOOT);
    reject = 1;
    assert(restart_now(1) == EPERM && !armed && !launches);
    reject = 0;
    launchError = EIO;
    assert(restart_now(1) == EIO && !armed && launches == 1);
    launchError = 0;
    assert(restart_now(0) == 0 && !armed && launches == 2);
    assert(restart_now(1) == 0 && armed && launches == 3);
    puts("PASS daemon parse, refusal, rollback, restart and Fastboot");
}
'''
binary = Path(sys.argv[1]) / "restart-route"
subprocess.run(["xcrun", "clang", "-I", source, "-x", "c", "-", "-o", binary], input=program,
               text=True, check=True)
subprocess.run([binary], check=True)
