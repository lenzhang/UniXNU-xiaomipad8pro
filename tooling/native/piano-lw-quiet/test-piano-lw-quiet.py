#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Offline test using a stand-in console and test-owned processes for STOP/CONT."""

import contextlib
import os
from pathlib import Path
import signal
import subprocess
import tempfile
import time
import unittest

SCRIPT = Path(__file__).with_name('piano-lw-quiet.sh')
STUBS = {
    'sysctl': 'cat "$MODEL/bootargs"',
    'stat': 'cat "$MODEL/console"',
    'pgrep': '''echo probe >> "$MODEL/trace"
[ ! -f "$MODEL/pgrep-fail" ] || exit 3
cat "$MODEL/audio"''',
    'pkill': '''[ "$*" = "-CONT -x audiomxd" ] || exit 2
echo sweep >> "$MODEL/trace"
[ ! -f "$MODEL/pkill-fail" ] || exit 3
status=1
while IFS= read -r pid; do
  kill -CONT "$pid" 2>/dev/null && status=0
done < "$MODEL/audio-pids"
exit "$status"''',
    'ps': '''[ ! -f "$MODEL/ps-fail" ] || exit 1
if grep -qxF -- "$7" "$MODEL/audio-pids"; then
  state=$(/bin/ps -o state= -p "$7") || exit 1
  printf '%s audiomxd\n' "$state"
else
  exec /bin/ps "$@"
fi''',
    'mv': '[ ! -f "$MODEL/mv-fail" ] && exec /bin/mv "$@"',
    'logger': 'echo "$*" >> "$MODEL/trace"',
    'sleep': '''echo "sleep $1" >> "$MODEL/trace"
while [ ! -f "$MODEL/step" ]; do /bin/sleep .02; done
rm -f "$MODEL/step"''',
}


class LoginWindowQuietTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.pidfile = self.root / 'piano-lw-quiet.pid'
        source = SCRIPT.read_text()
        runtime_path = 'pidfile=/private/var/run/piano-lw-quiet.pid'
        self.assertIn(runtime_path, source)
        self.script = self.root / SCRIPT.name
        self.script.write_text(source.replace(runtime_path, 'pidfile=$MODEL/piano-lw-quiet.pid'))
        for name, script in STUBS.items():
            path = self.root / name
            path.write_text('#!/bin/sh\n' + script + '\n')
            path.chmod(0o755)
        for name in ('bootargs', 'trace', 'audio', 'audio-pids'):
            (self.root / name).touch()
        self.put('console', 'root')
        self.env = {**os.environ, 'MODEL': temp.name, 'PATH': f'{temp.name}:/usr/bin:/bin'}

    def put(self, name, value):
        (self.root / name).write_text(f'{value}\n')

    def trace(self):
        return (self.root / 'trace').read_text().splitlines()

    def sleeps(self):
        return [line for line in self.trace() if line.startswith('sleep ')]

    def until(self, predicate):
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            if predicate():
                return
            time.sleep(.02)
        self.fail((self.root / 'trace').read_text())

    def start(self):
        count = len(self.sleeps())
        daemon = subprocess.Popen(['/bin/sh', self.script], env=self.env, start_new_session=True)
        self.addCleanup(self.kill_group, daemon)
        self.until(lambda: len(self.sleeps()) == count + 1)
        return daemon

    def step(self):
        count = len(self.sleeps())
        (self.root / 'step').touch()
        self.until(lambda: len(self.sleeps()) == count + 1)

    @staticmethod
    def kill_group(daemon):
        with contextlib.suppress(ProcessLookupError):
            os.killpg(daemon.pid, signal.SIGKILL)
        daemon.wait(timeout=5)

    def audio(self, *, candidate=True):
        proc = subprocess.Popen(['/bin/sleep', '60'])
        self.addCleanup(self.kill_audio, proc)
        with (self.root / 'audio-pids').open('a') as f:
            f.write(f'{proc.pid}\n')
        if candidate:
            self.put('audio', proc.pid)
        return proc

    @staticmethod
    def kill_audio(proc):
        if proc.poll() is None:
            proc.kill()
        proc.wait(timeout=5)

    @staticmethod
    def stopped(proc):
        state = subprocess.check_output(['/bin/ps', '-o', 'state=', '-p', str(proc.pid)], text=True)
        return state.strip().startswith('T')

    def test_login_logout_replacement_and_shutdown(self):
        daemon = self.start()
        first = self.audio()
        self.step()
        self.until(lambda: self.stopped(first))
        self.assertEqual(self.pidfile.read_text().strip(), str(first.pid))
        self.assertEqual(self.pidfile.stat().st_mode & 0o777, 0o600)
        self.step()
        self.step()
        self.assertEqual(self.sleeps(), ['sleep 1', 'sleep 2', 'sleep 2', 'sleep 1'])
        self.assertEqual(self.trace().count('probe'), 2)

        self.kill_audio(first)
        second = self.audio()
        self.step()
        self.until(lambda: self.stopped(second))
        self.assertEqual(self.pidfile.read_text().strip(), str(second.pid))

        self.put('console', 'owner')
        self.step()
        self.until(lambda: not self.stopped(second))
        self.assertFalse(self.pidfile.exists())
        probes = self.trace().count('probe')
        self.step()
        self.assertEqual(self.trace().count('probe'), probes)
        self.assertEqual(self.trace().count('sweep'), 2)
        self.assertEqual(self.sleeps()[-2:], ['sleep 5', 'sleep 5'])

        self.put('console', 'loginwindow')
        self.step()
        self.until(lambda: self.stopped(second))
        self.put('pgrep-fail', '')
        self.put('pkill-fail', '')
        # Leave the sleep blocked and signal only the daemon.
        daemon.terminate()
        self.assertEqual(daemon.wait(timeout=2), 0)
        self.until(lambda: not self.stopped(second))
        self.assertFalse(self.pidfile.exists())

    def test_failed_lookup_leaves_the_record_for_login_and_retry(self):
        audio = self.audio()
        self.start()
        self.until(lambda: self.stopped(audio))
        self.step()
        self.step()
        self.put('pgrep-fail', '')
        self.put('ps-fail', '')
        self.step()
        self.assertTrue(self.stopped(audio))
        self.assertEqual(self.pidfile.read_text().strip(), str(audio.pid))

        self.put('console', 'owner')
        self.step()
        self.until(lambda: not self.stopped(audio))
        self.assertTrue(self.pidfile.exists())
        self.assertEqual(self.sleeps()[-1], 'sleep 1')
        (self.root / 'ps-fail').unlink()
        self.step()
        self.assertFalse(self.pidfile.exists())

    def test_sigkill_and_logged_in_start_recover_with_a_failed_name_sweep(self):
        audio = self.audio()
        daemon = self.start()
        self.until(lambda: self.stopped(audio))
        daemon.kill()
        self.assertEqual(daemon.wait(timeout=2), -signal.SIGKILL)
        self.assertTrue(self.stopped(audio))
        self.assertEqual(self.pidfile.read_text().strip(), str(audio.pid))

        self.put('console', 'owner')
        self.put('pgrep-fail', '')
        self.put('pkill-fail', '')
        self.start()
        self.until(lambda: not self.stopped(audio))
        self.assertFalse(self.pidfile.exists())
        self.assertEqual(self.trace().count('probe'), 1)

    def test_failed_record_publish_leaves_audio_running(self):
        audio = self.audio()
        self.put('mv-fail', '')
        self.start()
        self.assertFalse(self.stopped(audio))
        self.assertFalse(self.pidfile.exists())
        self.assertEqual(list(self.root.glob('piano-lw-quiet.pid.*')), [])
        self.assertEqual(self.sleeps(), ['sleep 1'])

        (self.root / 'mv-fail').unlink()
        self.step()
        self.until(lambda: self.stopped(audio))
        self.assertEqual(self.pidfile.read_text().strip(), str(audio.pid))

    def test_logged_in_start_and_exit_sweep_without_a_record(self):
        first = self.audio()
        second = self.audio(candidate=False)
        for proc in (first, second):
            proc.send_signal(signal.SIGSTOP)
            self.until(lambda: self.stopped(proc))

        self.put('console', 'owner')
        daemon = self.start()
        for proc in (first, second):
            self.until(lambda: not self.stopped(proc))

        second.send_signal(signal.SIGSTOP)
        self.until(lambda: self.stopped(second))
        daemon.terminate()
        self.assertEqual(daemon.wait(timeout=2), 0)
        self.until(lambda: not self.stopped(second))
        self.assertFalse(self.pidfile.exists())
        self.assertEqual(self.trace(), ['sweep', 'sleep 5', 'sweep'])

    def test_reused_pid_does_not_signal_an_unrelated_process(self):
        audio = self.audio()
        audio.send_signal(signal.SIGSTOP)
        self.until(lambda: self.stopped(audio))
        self.put('piano-lw-quiet.pid', audio.pid)
        (self.root / 'audio-pids').write_text('')
        self.put('console', 'owner')
        self.start()
        self.assertTrue(self.stopped(audio))
        self.assertFalse(self.pidfile.exists())

    def test_opt_out_exits_without_polling_and_recovers_audio(self):
        audio = self.audio()
        audio.send_signal(signal.SIGSTOP)
        self.until(lambda: self.stopped(audio))
        self.put('bootargs', 'piano-lw-quiet=0')
        subprocess.run(['/bin/sh', self.script], env=self.env, check=True, timeout=5)
        self.until(lambda: not self.stopped(audio))
        self.assertEqual(self.trace(), ['sweep'])
        self.assertFalse(self.pidfile.exists())


if __name__ == '__main__':
    unittest.main()
