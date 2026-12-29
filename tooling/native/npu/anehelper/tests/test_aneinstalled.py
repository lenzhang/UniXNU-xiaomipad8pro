#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The installed helper. Workers and Attach (W-230) are fixtures without an IOKit library, live service, child signals or
system clock changes: how children are ended, and how the control connection is made and lost. Gate starts the helper as it is
installed (built without a definition, only its files moved to a test's folder), in front of the stand-in for the kext
(anekext_sim.c), with the skeleton on the model of the DSP: it offers an engine after a passed proof and never otherwise."""
from pathlib import Path
import os
import re
import shutil
import signal
import subprocess
import tempfile
import time
import unittest

import hostbuild
import test_anecore as core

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
#include "aneworker.h"

static int lookups, opens, releases, closes, hellos, waits, checked, unready;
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
    assert(connection == 22);
    if (selector == kPianoAneSelSetReady) {              // only ever "not ready" here: the engine is switched off
        assert(count == 2 && !in[0] && !in[1] && !data && !bytes && hellos == 1);
        unready++;
        return scenario("gone") ? kIOReturnNotAttached : KERN_SUCCESS;
    }
    assert(count == 1 && !data && !bytes);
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
    if (scenario("forwarded")) return kIOReturnTimeout;    // the main loop ends it over the call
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
#define aw_awake() (elapsed / 1e3)
#define main helper
#include "anehelper_main.c"
#undef main

int main(int argc, char **argv) {
    int rc = helper(argc, argv);
    printf("lookup=%d open=%d release=%d hello=%d wait=%d close=%d ms=%u unready=%d\n",
           lookups, opens, releases, hellos, waits, closes, elapsed, unready);
    return rc;
}
'''


class Attach(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(temp.cleanup)
        cls.tmp = Path(temp.name)
        (cls.tmp / 'off').write_text('')
        (cls.tmp / 'service.c').write_text(SERVICE)
        cls.exe = cls.tmp / 'installed'
        hostbuild.build(cls.exe, (str(cls.tmp / 'service.c'), 'anegate.c') + hostbuild.CORE, link=('-framework', 'IOKit'),
                        include=('-I', str(SRC), '-I', str(CONTROL), '-DPIANO_ANE_DISABLED="%s"' % (cls.tmp / 'off'), '-DPIANO_ANE_STORE="%s"' % (cls.tmp / 'store')))
        (cls.tmp / 'piano-ane-cpu').write_text('')
        os.chmod(cls.tmp / 'piano-ane-cpu', 0o755)

    def invoke(self, case, status, *args, log=subprocess.PIPE):
        result = subprocess.run([self.exe, *args], env={'CASE': case, 'PIANO_ANE_ADVERTISE': '1', 'ASAN_OPTIONS': 'detect_leaks=0', 'PATH': '/usr/bin:/bin',
                                'PIANO_ANE_TEST_OPTIONS': '1'}, timeout=30, text=True, stdout=subprocess.PIPE, stderr=log)
        self.assertEqual(result.returncode, status, result.stderr)
        fields = dict(pair.split('=') for pair in result.stdout.splitlines()[-1].split())
        return {k: int(v) for k, v in fields.items()}, result

    def test_rests_with_notices_and_stop(self):
        calls, proc = self.invoke('inert', 0)
        self.assertIn('not ready: switched off by ', proc.stderr)
        self.assertIn('exit stop=1 status=0', proc.stderr)
        self.assertGreaterEqual(calls.pop('wait'), 3)
        self.assertEqual(calls, dict(lookup=1, open=1, release=1, hello=1, close=1, ms=calls['ms'], unready=1))

    def test_takes_no_option(self):
        calls, proc = self.invoke('inert', 0, '--version')
        self.assertEqual(proc.stdout.splitlines()[0], 'piano-aned-helper advertise=1 control=2')
        self.assertFalse(any(calls.values()))
        for option in ('--ane-type', '--arch', '--store', '--trace', '--log', '--attach-only', '--ready-seconds', '--without-dsp'):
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
                self.assertEqual((calls['hello'], calls['close']), (1, 1))
                self.assertGreaterEqual(calls['ms'], elapsed)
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
                self.assertEqual((calls['hello'], calls['wait'], calls['close'], calls['unready']), (1, 0, 1, 0))

    def test_lost_connection_or_unexpected_call(self):
        for case in ('lost', 'forwarded', 'gone'):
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


OPTIONS = ("--ane-type", "--arch", "--store", "--daemon-root", "--routes", "--ready-seconds", "--log", "--trace", "--trace-calls", "--attach-only", "--without-dsp")


class Gate(unittest.TestCase):
    layout = core.Core.layout

    @classmethod
    def setUpClass(cls):
        temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(temp.cleanup)
        t = cls.t = Path(temp.name).resolve()
        cls.kext, cls.built, cls.off, cls.store = str(t / "anekext_sim.dylib"), t / "built", t / "off", t / "data" / "store"
        cls.mark = Path(str(cls.store) + ".proof")
        hostbuild.build(cls.kext, ("tests/anekext_sim.c",), mode=hostbuild.FAST, include=("-I", str(CONTROL)), link=("-dynamiclib", "-framework", "IOKit"))
        cls.built.mkdir()
        hostbuild.build(cls.built / "piano-aned-helper", hostbuild.HELPER, link=("-framework", "IOKit"), include=(
            "-I", str(CONTROL), '-DPIANO_ANE_STORE="%s"' % cls.store, '-DPIANO_ANE_DISABLED="%s"' % cls.off, "-DPIANO_ANE_FASTRPC_SECONDS=2"))
        hostbuild.build(cls.built / "piano-ane-cpu", hostbuild.CPU_CHILD)
        hostbuild.build(cls.built / "piano-ane-dsp", hostbuild.DSP_CHILD)

    def setUp(self):
        d = tempfile.TemporaryDirectory()
        self.addCleanup(d.cleanup)
        self.d = Path(d.name).resolve()
        self.log, self.said, self.folder = self.d / "log", self.d / "kext", self.d / "bin"
        self.cid = self.layout(self.d)
        shutil.copytree(self.built, self.folder)
        self.off.unlink(missing_ok=True), self.mark.unlink(missing_ok=True)
        shutil.rmtree(self.store, ignore_errors=True)

    def start(self, **env):
        """The program with its stderr in self.log and the stand-in's words in self.said."""
        with open(self.log, "ab") as log, open(self.said, "ab") as said:
            p = subprocess.Popen([str(self.folder / "piano-aned-helper")], stdout=said, stderr=log, stdin=subprocess.DEVNULL,
                                 env=dict(os.environ, DYLD_INSERT_LIBRARIES=self.kext, ASAN_OPTIONS="detect_leaks=0", KEXT_SIM_ID=self.cid, **env))
        self.addCleanup(lambda: p.poll() is None and (p.kill(), p.wait()))
        return p

    def text(self):
        return self.log.read_text() if self.log.exists() else ""

    def until(self, pattern, limit=60):
        end = time.monotonic() + limit
        while not re.search(pattern, self.text()):
            if time.monotonic() > end:
                self.fail("never: %s\n%s%s" % (pattern, self.text(), self.said.read_text()))
            time.sleep(0.02)

    def leave(self, p, limit=30):
        p.send_signal(signal.SIGTERM)
        self.assertEqual(p.wait(limit), 0, self.text())

    def child(self, text):
        """In the place of the DSP child: a shell script; $REAL is the real one."""
        (self.folder / "piano-ane-dsp").rename(self.folder / "real")
        (self.folder / "piano-ane-dsp").write_text("#!/bin/sh\nREAL='%s'\n%s\n" % (self.folder / "real", text))
        os.chmod(self.folder / "piano-ane-dsp", 0o755)

    def rests(self, why, **env):
        """It says why, stays attached and never ready, does nothing more, and goes when told."""
        p = self.start(**env)
        self.until(r"(?m)^not ready: " + why)
        before = self.text()
        time.sleep(1)
        self.assertIsNone(p.poll())
        self.assertEqual(self.text(), before)                                         # no retry, no second line
        children = subprocess.run(["pgrep", "-P", str(p.pid)], capture_output=True, text=True).stdout
        self.assertEqual(children, "")
        self.leave(p, 5)
        said = self.said.read_text()
        self.assertEqual(re.findall(r"kext: ready=(\d)", said), ["0"], said)           # "not ready", said once
        self.assertNotRegex(self.text(), r"(?m)^ready ")
        self.assertTrue(self.text().endswith("exit stop=1 status=0\n"), self.text())
        self.assertFalse(self.mark.exists())
        return self.text()

    def test_offers_the_engine_after_the_proof(self):
        p = self.start()
        self.until(r"(?m)^ready ane-type=0xd0 arch=h16 rc=0x0$")
        self.assertFalse(self.mark.exists())
        self.assertRegex(self.text(), r"(?s)\Astart pid=\d+ advertise=1 control=2\nattached .*\ngate: fastrpc serving after .*\ndsp proof: pass 1 of 4 .*"
                                      r"\ndsp proof: pass 2 of 4 .*\ndsp proof: pass 3 of 4 .*\ndsp proof: pass 4 of 4 .*\ndsp up: .*\nready ")
        self.until(r"(?m)^create pid=")                                               # the stand-in's client is let in (its model is not in the installed folders)
        self.assertRegex(self.said.read_text(), r"\Akext: opened\nkext: ready=0 .*\nkext: ready=1 type=0xd0 arch=h16\n")
        if p.poll() is None:
            p.send_signal(signal.SIGTERM)
        self.assertEqual(p.wait(30), 0)
        self.assertRegex(self.said.read_text(), r"kext: ready=0 [^\n]*\n(?!(.|\n)*ready=1)")

    def test_waits_for_fastrpc(self):
        p = self.start(KEXT_SIM_FASTRPC="2")
        self.until(r"(?m)^ready ")
        self.assertRegex(self.text(), r"(?m)^gate: fastrpc serving after 0\.[789]\d* s|^gate: fastrpc serving after 1\.")
        if p.poll() is None:
            p.send_signal(signal.SIGTERM)
        self.assertEqual(p.wait(30), 0)

    def test_without_fastrpc(self):
        for state in ("absent", "down"):
            with self.subTest(state):
                out = self.rests("the FastRPC service is not serving", KEXT_SIM_FASTRPC=state)
                self.assertRegex(out, r"(?m)^gate: fastrpc not serving after 2\.\d s: " + ("absent" if state == "absent" else "stage=5"))
                self.assertNotIn("dsp ", out)
                self.log.unlink(), self.said.unlink()

    def test_stop_while_waiting_for_fastrpc(self):
        p = self.start(KEXT_SIM_FASTRPC="down")
        self.until(r"(?m)^attached ")
        self.leave(p, 2)
        self.assertNotIn("not ready:", self.text())

    def test_switched_off(self):
        self.off.write_text("")
        out = self.rests("switched off by " + re.escape(str(self.off)))
        self.assertNotIn("dsp ", out)
        self.assertNotIn("gate:", out)
        self.assertFalse(self.store.exists())

    def test_a_dsp_that_does_not_open_or_computes_wrong(self):
        for model, why in {"nofile": "libpiano_npu_skel.so did not open", "nodriver": "libpiano_npu_skel.so did not open", "version": "not the version",
                           "nohmx": "no matrix unit", "wrong": "pass 1 of 4", "wrong@2": "pass 2 of 4", "wrong@3": "pass 3 of 4", "fail@3": "pass 3 of 4",
                           "abort@2": "pass 2 of 4"}.items():
            with self.subTest(model):
                self.setUp()
                self.child('NPU_MODEL=%s exec "$REAL"' % model)
                out = self.rests("the DSP did not pass its proof")
                self.assertRegex(out, "(?m)^dsp down: .*" + why)
                self.assertEqual(out.count("dsp down: "), 1)

    def test_a_dsp_child_that_ends(self):
        for name, script in {"exit": "exit 1", "crash": "kill -SEGV $$", "in the proof": '(sleep 0.05; kill -KILL $$) & NPU_MODEL=slow exec "$REAL"'}.items():
            with self.subTest(name):
                self.setUp()
                self.child(script)
                self.assertRegex(self.rests("the DSP did not pass its proof"), "(?m)^dsp down: the child ended before it was ready")

    def test_no_dsp_child(self):
        (self.folder / "piano-ane-dsp").unlink()
        self.assertNotIn("gate:", self.rests("no piano-ane-dsp beside this binary"))

    def test_no_cpu_child(self):
        (self.folder / "piano-ane-cpu").unlink()
        self.assertEqual(self.start().wait(30), 0)
        self.assertRegex(self.text(), r"\nno piano-ane-cpu beside this binary; nothing to do\n\Z")

    def test_stop_during_the_proof(self):
        self.child('NPU_MODEL=hang exec "$REAL"')
        p = self.start()
        self.until(r"(?m)^dsp session: ")
        self.assertTrue(self.mark.exists())
        self.leave(p, 6)                                                              # the child gets 3 s to leave
        self.assertFalse(self.mark.exists())
        self.assertNotIn("ready=1", self.said.read_text())

    def test_two_proofs_that_never_ended_are_the_last(self):
        """The system goes down in the proof: here the helper is killed in it."""
        self.child('NPU_MODEL=hang exec "$REAL"')
        for n in (1, 2):
            p = self.start()
            self.until(r"(?s)(?:dsp session: .*){%d}" % n)
            self.assertRegex(self.mark.read_text(), r"\A%d \d+-\d+\n\Z" % n)
            p.kill(), p.wait()
        self.log.unlink(), self.said.unlink()
        kept = self.mark.read_text()
        p = self.start()
        self.until(r"(?m)^not ready: no proof of the DSP")
        self.assertRegex(self.text(), r"(?m)^gate: 2 proofs of the DSP by this program never ended; no more of them \(remove " + re.escape(str(self.mark)))
        self.assertNotIn("dsp ", self.text())
        self.leave(p)
        self.assertEqual(self.mark.read_text(), kept)
        # Another binary starts over; the mark goes with its first proof that ends.
        self.log.unlink(), self.said.unlink(), (self.folder / "piano-ane-dsp").unlink(), (self.folder / "real").rename(self.folder / "piano-ane-dsp")
        os.utime(self.folder / "piano-aned-helper", (1, 1))
        p = self.start()
        self.until(r"(?m)^ready ")
        self.assertFalse(self.mark.exists())

    def test_a_dsp_child_that_does_not_leave(self):
        # It ignores everything but SIGKILL; the shell keeps its process id for whoever looks for it afterwards.
        self.child("trap '' TERM INT HUP PIPE\necho stubborn=$$ >&2\nwhile :; do read -t 1 x </dev/zero; done")
        p = self.start()
        self.until(r"(?m)^stubborn=\d+$")
        began = time.monotonic()
        self.leave(p)
        self.assertTrue(2.9 < time.monotonic() - began < 8)
        with self.assertRaises(ProcessLookupError):
            os.kill(int(re.search(r"stubborn=(\d+)", self.text()).group(1)), 0)

    def test_the_children_get_a_fixed_environment(self):
        self.child('echo "noise=${PIANO_FASTRPC_MMAP-none} home=$HOME inserted=${DYLD_INSERT_LIBRARIES-none}" >&2; exit 1')
        self.assertRegex(self.rests("the DSP did not pass its proof", PIANO_FASTRPC_MMAP="1"), r"(?m)^noise=none home=/var/empty inserted=none$")

    def test_the_words_of_the_binary(self):
        words = subprocess.run(["strings", "-a", str(self.built / "piano-aned-helper")], check=True, capture_output=True, text=True).stdout.splitlines()
        self.assertEqual([w for w in words if w in OPTIONS], [])


if __name__ == '__main__':
    unittest.main()
