#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""W-230 host fixtures. No IOKit library, live service, child signals or system clock changes."""
from pathlib import Path
import subprocess
import tempfile
import unittest

SRC = Path(__file__).resolve().parents[1]
CONTROL = SRC.parents[3] / 'package/PianoAne'


def compile_fixture(folder, name, body):
    out = Path(folder) / name
    subprocess.run(['clang', '-O1', '-Wall', '-Wextra', '-Werror', '-I', SRC, '-I', CONTROL,
                    '-x', 'c', '-', '-o', out], input=body, check=True, text=True, timeout=45)
    return out


# Use synthetic PIDs only in this translation unit. No signal or wait may escape.
WORKERS = r'''
#include <assert.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static long long awake_ns, sleep_ns;
static int killed, gone;
static int fake_clock(clockid_t clock, struct timespec *ts) {
    long long ns = awake_ns + (clock == CLOCK_MONOTONIC ? sleep_ns : 0);
    *ts = (struct timespec){ns / 1000000000, ns % 1000000000};
    return 0;
}
static int advance(const struct timespec *ts, struct timespec *remaining) {
    (void)remaining;
    awake_ns += ts->tv_nsec;
    return 0;
}
static int signal_child(pid_t pid, int sig) {
    assert(pid >= 1 && pid <= 3 && sig == SIGKILL);
    assert(!(killed & (1 << pid)));
    killed |= 1 << pid;
    return 0;
}
static pid_t poll_child(pid_t pid, int *status, int flags) {
    assert(pid >= 1 && pid <= 3 && flags == WNOHANG);
    *status = 0;
    return (gone & (1 << pid)) ? pid : 0;
}
#define clock_gettime fake_clock
#define nanosleep advance
#define kill signal_child
#define waitpid poll_child
#include "aneworker.c"

int main(int argc, char **argv) {
    assert(argc == 2);
    AWorker *w[4] = {0};
    for (int i = 1; i <= 3; i++) {
        w[i] = calloc(1, sizeof *w[i]);
        w[i]->fd = -1;
        w[i]->pid = i;
    }
    const double end = aw_awake() + 3;
    if (!strcmp(argv[1], "readers")) awake_ns = 3000000000LL; // readers used the whole grace period
    if (!strcmp(argv[1], "early")) gone = 14;
    if (!strcmp(argv[1], "mixed")) gone = 4;
    if (!strcmp(argv[1], "sleep")) {
        AWorker *worker = w[1];
        worker->state = kStarting;
        worker->cfg.open_limit_s = 20;
        worker->started = aw_awake();
        awake_ns += 1000000000LL;
        sleep_ns += 3600000000000LL;
        aw_poll(worker);
        assert(worker->state == kStarting && aw_wake(worker) == 19);
        AWProgram p = {.w = worker, .state = kRunning, .limit = 3};
        worker->all = &p;
        worker->state = kUp;
        aw_poll(worker);
        assert(worker->state == kUp && aw_wake(worker) == 2);
        worker->all = NULL;
        gone = 14;
    }
    aw_destroy(w, 4, end);
    printf("%.3f %d\n", aw_awake(), killed);
}
'''


class Workers(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(temp.cleanup)
        cls.exe = compile_fixture(temp.name, 'workers', WORKERS)

    def check_stop(self, case, expected):
        result = subprocess.check_output([self.exe, case], timeout=5, text=True)
        self.assertEqual(result.strip(), expected)

    def test_shared_reap_after_readers(self):
        self.check_stop('readers', '4.000 14')

    def test_shared_grace_then_reap(self):
        self.check_stop('stalled', '4.000 14')

    def test_reaped_worker_is_never_signalled(self):
        self.check_stop('mixed', '4.000 10')

    def test_clean_children_do_not_wait(self):
        self.check_stop('early', '0.000 0')

    def test_sleep_is_not_work_time(self):
        self.check_stop('sleep', '1.000 0')


if __name__ == '__main__':
    unittest.main()
