#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""W-230 host fixtures. No IOKit library, live service, child signals or system clock changes."""
from pathlib import Path
import subprocess
import tempfile
import unittest

SRC = Path(__file__).resolve().parents[1]
CONTROL = SRC.parents[3] / 'package/PianoAne'


def compile_fixture(folder, name, body, *link):
    out = Path(folder) / name
    subprocess.run(['clang', '-O1', '-Wall', '-Wextra', '-Werror', '-I', SRC, '-I', CONTROL,
                    '-x', 'c', '-', *link, '-o', out], input=body, check=True, text=True, timeout=45)
    return out


# Use synthetic PIDs only in this translation unit. No signal or wait may escape.
WORKERS = r'''
#include <assert.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static long long awake_ns, sleep_ns;
static int killed, gone, closed;
static int close_socket(int fd) { assert(fd >= 11 && fd <= 13); closed++; return 0; }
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
    assert(closed == 3);
    assert(pid >= 1 && pid <= 3 && flags == WNOHANG);
    *status = 0;
    return (gone & (1 << pid)) ? pid : 0;
}
#define close close_socket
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
    for (int i = 1; i <= 3; i++) {
        w[i]->fd = 10 + i;
        if (!strcmp(argv[1], "active")) {
            AWProgram *p = aw_add(w[i], &(AWSpec){0}, NULL);
            p->state = kRunning;
            p->slot = 0;
            w[i]->slot[0] = p;
        }
    }
    aw_destroy(w, 4, end);
    assert(closed == 3);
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

    def test_close_all_sockets_before_waiting_even_with_active_jobs(self):
        self.check_stop('active', '4.000 14')

    def test_clean_children_do_not_wait(self):
        self.check_stop('early', '0.000 0')

    def test_sleep_is_not_work_time(self):
        self.check_stop('sleep', '1.000 0')


SERVICE = r'''
#include <assert.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "PianoAneControl.h"

static int lookups, opens, releases, closes, hellos, waits, checked;
unsigned elapsed;
static int scenario(const char *name) { return !strcmp(getenv("CASE"), name); }
static io_service_t lookup(const char *name) {
    assert(!strcmp(name, kPianoAneControlClass));
    lookups++;
    if (scenario("absent") || (scenario("late") && lookups < 4)) return 0;
    checked = 0;
    return 11;
}
static CFTypeRef property(io_service_t service, CFStringRef key) {
    assert(service == 11 && CFEqual(key, CFSTR("ForwardsWhenReady")));
    checked = 1;
    if (scenario("stop-before-open")) raise(SIGTERM);
    if (scenario("legacy")) return NULL;
    return CFRetain(scenario("false") ? kCFBooleanFalse : kCFBooleanTrue);
}
static kern_return_t open_service(io_service_t service, io_connect_t *conn) {
    assert(service == 11 && checked);
    opens++;
    if (scenario("term") || scenario("interrupt") || scenario("busy") ||
        (scenario("leaving") && opens < 3)) return kIOReturnExclusiveAccess;
    if (scenario("open-error")) return kIOReturnNoMemory;
    *conn = 22;
    return KERN_SUCCESS;
}
static kern_return_t method(io_connect_t connection, uint32_t selector, const uint64_t *in,
                            uint32_t count, const void *data, size_t bytes, uint64_t *out,
                            uint32_t *n, void *record, size_t *size) {
    assert(connection == 22 && count == 1 && !data && !bytes);
    if (selector == kPianoAneSelHello) {
        assert(*in == kPianoAneControlVersion && *n >= 1);
        hellos++;
        if (scenario("unsupported")) return kIOReturnUnsupported;
        if (scenario("detached")) return kIOReturnNotAttached;
        if (scenario("memory")) return kIOReturnNoMemory;
        if (scenario("ipc")) return MACH_SEND_INVALID_DEST;
        *n = scenario("empty") ? 0 : 1;
        out[0] = scenario("old") ? 1 : kPianoAneControlVersion;
        return KERN_SUCCESS;
    }
    // Nothing can reach a real user client. Any SetReady or client operation fails the test.
    assert(selector == kPianoAneSelWaitRequest && *size >= sizeof(PianoAneRequestHeader));
    assert(*in > 0 && *in <= kPianoAneMaxWaitMs);
    waits++;
    if (scenario("lost")) return kIOReturnNotAttached;
    if (waits == 1) return kIOReturnTimeout;
    if (waits == 2) {
        PianoAneRequestHeader h = {.kind = scenario("forwarded") ? kPianoAneKindCall : kPianoAneKindClientClosed};
        memcpy(record, &h, sizeof h);
        *size = sizeof h;
        return KERN_SUCCESS;
    }
    raise(SIGTERM);
    return kIOReturnAborted;
}
static int advance(useconds_t usec) {
    elapsed += usec / 1000;
    if (scenario("term")) raise(SIGTERM);
    if (scenario("interrupt")) raise(SIGINT);
    return 0;
}
#define IOServiceMatching(name) (name)
#define IOServiceGetMatchingService(port, name) lookup(name)
#define IORegistryEntryCreateCFProperty(service, key, allocator, options) property(service, key)
#define IOServiceOpen(service, task, type, conn) open_service(service, conn)
#define IOObjectRelease(service) ((void)++releases)
#define IOServiceClose(conn) ((void)++closes)
#define IOConnectCallMethod method
#define usleep advance
#define clock_gettime_nsec_np(clock) (assert((clock) == CLOCK_UPTIME_RAW), (uint64_t)elapsed * 1000000)
#define main helper
#include "anehelper_main.c"
#undef main

int main(int argc, char **argv) {
    int rc = helper(argc, argv);
    printf("lookup=%d open=%d release=%d hello=%d wait=%d close=%d ms=%u\n",
           lookups, opens, releases, hellos, waits, closes, elapsed);
    return rc;
}
'''


class Installed(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(temp.cleanup)
        cls.tmp = Path(temp.name)
        cls.exe = compile_fixture(cls.tmp, 'installed', SERVICE, '-framework', 'CoreFoundation')

    def invoke(self, case, status, *args, log=subprocess.PIPE):
        result = subprocess.run([self.exe, *args], env={'CASE': case, 'PIANO_ANE_ADVERTISE': '1',
                                'PIANO_ANE_TEST_OPTIONS': '1'}, timeout=5, text=True, stdout=subprocess.PIPE, stderr=log)
        self.assertEqual(result.returncode, status, result.stderr)
        fields = dict(pair.split('=') for pair in result.stdout.splitlines()[-1].split())
        return {k: int(v) for k, v in fields.items()}, result

    def test_inert_with_notices_and_stop(self):
        calls, proc = self.invoke('inert', 0)
        self.assertIn('advertise=0 control=2', proc.stderr)
        self.assertIn('exit handled=0 announced=0 stop=1', proc.stderr)
        self.assertEqual(calls, dict(lookup=1, open=1, release=1, hello=1, wait=3, close=1, ms=0))

    def test_no_runtime_advertisement(self):
        calls, proc = self.invoke('inert', 0, '--version')
        self.assertEqual(proc.stdout.splitlines()[0], 'piano-aned-helper advertise=0 control=2')
        self.assertFalse(any(calls.values()))
        for option in ('--ane-type', '--arch', '--store', '--trace', '--log', '--attach-only', '--ready-seconds'):
            with self.subTest(option=option):
                self.assertFalse(any(self.invoke('inert', 2, option, '1')[0].values()))

    def test_legacy_service_never_opened(self):
        for case in ('legacy', 'false'):
            with self.subTest(case=case):
                calls, _ = self.invoke(case, 0)
                self.assertEqual((calls['open'], calls['release']), (0, 1))

    def test_late_publication_and_exclusive_release(self):
        for case, elapsed in [('late', 300), ('leaving', 200)]:
            with self.subTest(case=case):
                calls, _ = self.invoke(case, 0)
                self.assertEqual((calls['ms'], calls['hello'], calls['close']), (elapsed, 1, 1))
                self.assertEqual(calls['release'], calls['open'])

    def test_supervisor_can_retry_later(self):
        for case in ('absent', 'busy'):
            with self.subTest(case=case):
                calls, _ = self.invoke(case, 1)
                self.assertEqual((calls['ms'], calls['hello']), (5000, 0))
                self.assertEqual(calls['release'], calls['open'])
        self.assertEqual(self.invoke('open-error', 1)[0]['close'], 0)

    def test_stop_before_open(self):
        calls, proc = self.invoke('stop-before-open', 0)
        self.assertEqual((calls['release'], calls['open']), (1, 0))
        self.assertIn('stop=1 status=0', proc.stderr)

    def test_stop_during_open_retry(self):
        for case in ('term', 'interrupt'):
            with self.subTest(case=case):
                calls, _ = self.invoke(case, 0)
                self.assertEqual((calls['open'], calls['release'], calls['hello'], calls['ms']), (1, 1, 0, 100))

    def test_transient_hello_errors(self):
        for case in ('detached', 'memory', 'ipc', 'empty'):
            with self.subTest(case=case):
                calls, proc = self.invoke(case, 1)
                self.assertIn('stop=0 status=1', proc.stderr)
                self.assertEqual((calls['hello'], calls['wait'], calls['close']), (1, 0, 1))

    def test_refusal_or_version_mismatch(self):
        for case in ('unsupported', 'old'):
            with self.subTest(case=case):
                calls, _ = self.invoke(case, 0)
                self.assertEqual((calls['hello'], calls['wait'], calls['close']), (1, 0, 1))

    def test_lost_connection_or_unexpected_call(self):
        for case in ('lost', 'forwarded'):
            with self.subTest(case=case):
                calls, _ = self.invoke(case, 1)
                self.assertEqual(calls['close'], 1)

    def test_log_rotation(self):
        log = self.tmp / 'log'
        log.write_bytes(b'x' * ((1 << 20) + 1))
        with log.open('ab') as f:
            self.invoke('inert', 0, log=f)
        self.assertTrue(log.read_text().startswith('start pid='))
        self.assertEqual(log.with_suffix('.1').stat().st_size, (1 << 20) + 1)


if __name__ == '__main__':
    unittest.main()
