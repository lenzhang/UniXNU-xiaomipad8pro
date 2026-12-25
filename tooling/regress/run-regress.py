#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the tablet regression read-backs of checks.tsv over SSH and grade every row.

    python3 tooling/regress/run-regress.py PAD [--checks FILE] [--out DIR] [--only SUBSTR ...] [--sleep-once] [--quick]

PAD is a unit label of the installer (pad1, pad2, or a registry label). The SSH target, the interface and the identity
come from the installer's own helpers (tooling/w49-ultimate-installer/pad_install.py: PAD_INSTALL_<PAD>_SSH_TARGET,
PAD_INSTALL_<PAD>_SSH_IFACE, PAD_INSTALL_SSH_KEY, PAD_INSTALL_UNITS), so nothing here names an address, a serial or a
host path. A row's command runs on the tablet through `sh -c` as the console user and is read-only (the one launchctl it
may hold is `launchctl print-disabled <domain>`). A command that begins with `sudo ` runs through the installer's sudo
transport instead: everything after that word goes to `sudo -S -p '' sh -c` with the credential (PAD_INSTALL_SUDO_SECRET)
on standard input, never in argv and never in a file this tool writes.

Result of a row: PASS, FAIL, TIMEOUT (the command did not answer in its time; a failure), ERROR (the remote shell never
ran: SSH lost or sudo refused; a failure) or SKIP (a need of the row is not met on this boot, so nothing was judged).
A need is read before the command: display-on, content (swaps in the last second), uptime>=N, uptime<=N, idle>=N (no
HID input for N seconds), slept (a suspend since boot), aerial, vp09. --sleep-once first sleeps the pad once with a timer
wake 90 s out (the ledger's owner-free sleep read-back; the pad must come back in the same boot) so the slept rows run;
REGRESS_SLEEP_WAIT_S bounds that wait (240 s).

The rule of a row (README.md) is a list of clauses joined by " && ":
    re PATTERN               a line of the output matches
    nore PATTERN             no line of the output matches
    count PATTERN -> EXPR    n = the number of matching lines
    num PATTERN -> EXPR      the named groups of the first match (int or float when they read as one, else text)
    skip unless PATTERN      SKIP when no line matches
EXPR also sees host_now (the host's seconds when the command was sent) and kmg(value, unit).

Writes OUT/regress.tsv (a "# key=value" line per fact of the boot, then one line per row) and prints a summary.
Exit 0 when no row failed, 1 when any row FAILed, timed out or errored, 2 when the checks file, the SSH target or the
sudo credential could not be used.
"""
import argparse
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
INSTALLER = HERE.parent / "w49-ultimate-installer"
COLUMNS = ("id", "ledger", "command", "expected", "known_positive", "needs", "owner_free", "verified", "opts")
ANCHOR = "REGRESS-RC="
REMOTE_RC = re.compile(rf"^[ \t]*{ANCHOR}(\d+)[ \t]*\r?$", re.M)
# The installer's own codes for "no destination" and "timed out"; 255 is ssh's own connection failure.
NO_TARGET, TIMED_OUT, SSH_LOST = 69, 124, 255
# A transport failure, not an answer: the read is tried again after a settle (12-15: both pads timed out in the banner
# exchange right after the first disk boot, then answered the same rows minutes later). Rows are read-only, so a second
# try changes nothing. REGRESS_SSH_TRIES (3) and REGRESS_SSH_SETTLE_S (15) bound it.
TRANSPORT = re.compile(r"banner exchange|No SSH destination|kex_exchange_identification|ssh_exchange_identification|"
                       r"Connection (?:timed out|refused|reset|closed)|Operation timed out|No route to host|Host is down")
RULE_KINDS = ("re", "nore", "count", "num", "skip unless")
NEED = re.compile(r"(display-on|content|slept|aerial|vp09|(?:uptime|idle)(?:<=|>=)\d+)")
# A read-back changes nothing: no redirect but the three harmless ones, none of these words.
MUTATING = re.compile(r">|\btee\b|\brm\b|\bkill\w*|\breboot\b|\bsleepnow\b|sysctl\s+-w\b|\bdefaults\s+write\b|\blaunchctl\b")
HARMLESS = ("2>/dev/null", "2>&1", ">/dev/null")
# Read-only launchctl queries for the override table, the two services checked by the rows, and the startup row's three jobs ("$j").
READONLY_LAUNCHCTL = re.compile(
    r"\blaunchctl (?:print-disabled (?:system|gui/[0-9]+|user/[0-9]+)|"
    r'print system/(?:com\.unixnu\.piano-lw-quiet|com\.unixnu\.piano-system|com\.apple\.WindowServer)|print "\$j")(?![\w./-])')
ID = re.compile(r"[a-z0-9][a-z0-9-]*")
CLOCK_READ = "/usr/sbin/sysctl -n kern.boottime; /bin/date +%s"
# The one SSH command that reads every need (key=value lines).
PROBE = (
    'echo "uuid=$(/usr/sbin/sysctl -n kern.uuid)"; '
    'echo "session=$(/usr/sbin/sysctl -n kern.bootsessionuuid)"; '
    'echo "boot=$(/usr/sbin/sysctl -n kern.boottime | /usr/bin/sed -E \'s/.*sec = ([0-9]+).*/\\1/\')"; '
    'echo "now=$(/bin/date +%s)"; '
    'echo "dpu=$(/usr/sbin/sysctl -n machdep.piano_dpu_idle_state 2>/dev/null | '
    '/usr/bin/grep -oE \'display=(on|off)|content_frames=[0-9]+\' | /usr/bin/tr \'\\n\' \' \')"; '
    'echo "idle=$(/usr/sbin/ioreg -c IOHIDSystem | /usr/bin/sed -nE \'s/.*"HIDIdleTime" = ([0-9]+).*/\\1/p\' | '
    '/usr/bin/head -1)"; '
    'echo "suspends=$(/usr/sbin/sysctl -n machdep.piano_sleep 2>/dev/null | /usr/bin/sed -E \'s/^.*suspends ([0-9]+).*/\\1/\')"; '
    'echo "vp09=$(/usr/sbin/sysctl -n machdep.piano_video_vt_state 2>/dev/null | /usr/bin/grep -oE \'vp09-asked [0-9]+\')"; '
    '/usr/bin/pgrep -x WallpaperAerialsExtension >/dev/null && echo "aerial=running" || echo "aerial=absent"'
)
FUNCTIONS = {"abs": abs, "min": min, "max": max, "round": round, "kmg": lambda value, unit: value * {"K": 1024, "M": 1 << 20, "G": 1 << 30}[unit]}


class ConfigError(Exception):
    pass


def number(text):
    for cast in (int, float):
        try:
            return cast(text)
        except ValueError:
            pass
    return text


class Clause:
    """One clause of a rule. Line patterns are compiled multiline; num reads across lines."""

    def __init__(self, text):
        match = re.fullmatch(r"(skip unless|nore|count|num|re)\s+(.+)", text, re.S)
        if not match or match[1] not in RULE_KINDS:
            raise ConfigError(f"rule clause {text!r}: wanted one of {' / '.join(RULE_KINDS)}")
        self.kind, rest = match[1], match[2]
        self.expression = ""
        if self.kind in ("num", "count"):
            rest, arrow, self.expression = rest.rpartition(" -> ")
            if not arrow:
                raise ConfigError(f"{self.kind} clause needs \" -> expression\": {text!r}")
            try:
                self.code = compile(self.expression, "<rule>", "eval")
            except SyntaxError as error:
                raise ConfigError(f"expression {self.expression!r}: {error.msg}") from None
        try:
            self.pattern = re.compile(rest, re.M | re.S if self.kind == "num" else re.M)
        except re.error as error:
            raise ConfigError(f"pattern {rest!r}: {error}") from None
        self.text = text


class Check:
    """One row of checks.tsv."""

    def __init__(self, line, number):
        fields = line.split("\t")
        if len(fields) == len(COLUMNS) - 1:
            fields.append("")   # a row without options ends at its verified column
        if len(fields) != len(COLUMNS):
            raise ConfigError(f"line {number}: {len(fields)} tab-separated fields, wanted {len(COLUMNS)}: {COLUMNS}")
        for name, value in zip(COLUMNS, fields):
            setattr(self, name, value.strip())
        if not ID.fullmatch(self.id):
            raise ConfigError(f"line {number}: id {self.id!r}")
        self.root = self.command.startswith("sudo ")
        if self.owner_free not in ("yes", "no"):
            raise ConfigError(f"{self.id}: owner-free is yes or no")
        self.owner_free = self.owner_free == "yes"
        if not self.known_positive or not self.verified:
            raise ConfigError(f"{self.id}: known-positive and verified columns are required")
        self.needs = self.needs.split()
        for need in self.needs:
            if not NEED.fullmatch(need):
                raise ConfigError(f"{self.id}: unknown need {need!r}")
        self.rule = [Clause(clause) for clause in self.expected.split(" && ")]
        self.opts = dict(option.split("=", 1) if "=" in option else (option, "") for option in self.opts.split())
        self.timeout = float(self.opts.pop("timeout", 60))
        self.slow = "slow" in self.opts   # a row that waits minutes: --quick leaves it out
        self.line = number
        body = READONLY_LAUNCHCTL.sub(" ", self.command)
        for harmless in HARMLESS:
            body = body.replace(harmless, "")
        found = MUTATING.search(body)
        if found:
            raise ConfigError(f"{self.id}: the command is not read-only: {found[0]!r}")


def load_checks(path):
    """The rows of checks.tsv: "#" lines and blank lines are comments."""
    checks, seen = [], set()
    for number, line in enumerate(path.read_text().splitlines(), 1):
        if not line.strip() or line.startswith("#"):
            continue
        check = Check(line, number)
        if check.command.rstrip().endswith((";", "&")):
            raise ConfigError(f"{check.id}: the command ends with {check.command.rstrip()[-1]!r}; the runner appends its own command")
        if check.id in seen:
            raise ConfigError(f"line {number}: id {check.id} appears twice")
        seen.add(check.id)
        checks.append(check)
    if not checks:
        raise ConfigError(f"{path}: no rows")
    return checks


def grade(check, text, host_now):
    """(status, detail) of one row's output. A clause that is false names what it saw."""
    for clause in check.rule:
        found = clause.pattern.search(text)
        if clause.kind == "skip unless":
            if not found:
                return "SKIP", f"needs: no line of this boot reads like {clause.pattern.pattern!r}"
            continue
        if clause.kind == "re" and not found:
            return "FAIL", f"no line matches {clause.pattern.pattern!r}"
        if clause.kind == "nore" and found:
            return "FAIL", f"a line the fix must remove: {found[0].strip()[:200]!r}"
        if clause.kind in ("count", "num"):
            if clause.kind == "count":
                names = {"n": sum(1 for _ in clause.pattern.finditer(text))}
            elif found:
                samples = found.groupdict()
                if check.command == CLOCK_READ and samples.get("boot") and samples.get("now"):
                    # The clock rule captures both samples from this attempt, including after any SSH settle.
                    missing = [need for need in check.needs if need.startswith("uptime") and need_missing(need, samples)]
                    if missing:
                        return "SKIP", "needs: " + ", ".join(missing)
                names = {key: number(value) for key, value in samples.items()}
            else:
                return "FAIL", f"the output does not match {clause.pattern.pattern[:120]!r}: {text.strip()[:160]!r}"
            names.update(FUNCTIONS, host_now=host_now)
            if not eval(clause.code, {"__builtins__": {}}, names):
                seen = ", ".join(f"{key}={value!r}" for key, value in names.items() if key not in FUNCTIONS)
                return "FAIL", f"{clause.expression!r} is false ({seen})"
    sample = " | ".join(line.strip() for line in text.splitlines() if line.strip())
    return "PASS", sample[:160]


def need_missing(need, facts):
    """True when this boot does not satisfy the need."""
    if need == "display-on":
        return "display=on" not in facts.get("dpu", "")
    if need == "content":
        return not re.search(r"content_frames=[1-9]", facts.get("dpu", ""))
    if need == "slept":
        return not facts.get("suspends", "").isdigit() or int(facts["suspends"]) < 1
    if need == "aerial":
        return facts.get("aerial") != "running"
    if need == "vp09":
        return not re.search(r"vp09-asked [1-9]", facts.get("vp09", ""))
    if need.startswith("idle>="):
        return not facts.get("idle", "").isdigit() or int(facts["idle"]) < int(need[6:]) * 10 ** 9
    if not (facts.get("now", "").isdigit() and facts.get("boot", "").isdigit()):
        return True
    uptime = int(facts["now"]) - int(facts["boot"])
    return uptime < int(need[8:]) if need.startswith("uptime>=") else uptime > int(need[8:])


BOOT = re.compile(r"[0-9A-Fa-f]{8}(?:-[0-9A-Fa-f]{4}){3}-[0-9A-Fa-f]{12}")
SLEEP_PROBE = ("echo \"$(/usr/sbin/sysctl -n kern.bootsessionuuid) "
               "$(/usr/sbin/sysctl -n machdep.piano_sleep | /usr/bin/sed -E 's/^.*suspends ([0-9]+).*/\\1/')\"")


class Regress:
    """The installer's SSH transport (its unit records, env overrides, sudo credential), pointed at one tablet."""

    def __init__(self, pad, out):
        sys.path.insert(0, str(INSTALLER))
        import pad_install
        if pad not in pad_install.units():
            raise ConfigError(f"unknown pad {pad!r}: known are {', '.join(pad_install.units())}")
        self.errors = (pad_install.Stop,)
        # The installer object keeps a run folder of its own; a read-back's stays out of the install runs.
        self.scratch = tempfile.mkdtemp(prefix="regress-runs-")
        os.environ["PAD_INSTALL_RUNS"] = self.scratch
        self.run = pad_install.Install(argparse.Namespace(pad=pad))
        self.out = out
        self.log = out / "ssh.log"
        self.sleep_note = ""
        self.tries = max(1, int(os.environ.get("REGRESS_SSH_TRIES", 3)))
        self.settle = float(os.environ.get("REGRESS_SSH_SETTLE_S", 15))
        self.retried = []     # (what, tries, recovered) per read that met a transport failure
        self.gone = False     # a whole series failed and nothing answered since: one try each until something does

    def close(self):
        shutil.rmtree(self.scratch, ignore_errors=True)

    def ssh(self, command, timeout, sudo=False):
        result = self.run.remote("sh -c " + shlex.quote(command), self.log, timeout, sudo=sudo)
        return result.returncode, result.stdout

    def settled(self, what, command, timeout, sudo=False):
        """Return SSH's exit, output, attempt count and the host time when the last attempt was sent."""
        tries = 1 if self.gone else self.tries
        for attempt in range(1, tries + 1):
            host_now = int(time.time())
            code, output = self.ssh(command, timeout, sudo=sudo)
            if code not in (NO_TARGET, SSH_LOST) or not TRANSPORT.search(output) or REMOTE_RC.search(output):
                self.gone = False
                if attempt > 1:
                    self.retried.append((what, attempt, True))
                return code, output, attempt, host_now
            if attempt < tries:
                time.sleep(self.settle)
        self.gone = True
        self.retried.append((what, tries, False))
        return code, output, tries, host_now

    def facts(self):
        """Every need of this boot, as the PROBE command's key=value lines."""
        code, output, _, _ = self.settled("need read", PROBE, 30)
        if code != 0 or "uuid=" not in output:
            raise ConfigError(f"the tablet did not answer the need read (exit {code}): {output.strip()[-200:]!r}")
        return dict(line.split("=", 1) for line in output.splitlines() if "=" in line)

    def read(self, check):
        """Run one row: its command, then the exit line the remote shell appends."""
        command = check.command[5:] if check.root else check.command
        started = time.monotonic()
        code, output, tries, host_now = self.settled(check.id, command + f'; echo "{ANCHOR}$?"', check.timeout, sudo=check.root)
        seconds = round(time.monotonic() - started, 1)
        markers = list(REMOTE_RC.finditer(output))
        if markers:
            # SSH diagnostics can follow the remote shell's exit line in the merged stream.
            marker = markers[-1]
            status, detail = grade(check, output[:marker.start()], host_now)
            if status == "PASS" and int(marker[1]) not in (0, 1):
                return "FAIL", f"the command exited {marker[1]} ({detail[:120]})", seconds
            return status, detail, seconds
        if code == TIMED_OUT:
            return "TIMEOUT", f"no answer in {check.timeout:.0f} s", seconds
        if code in (NO_TARGET, SSH_LOST):
            after = f" ({tries} tries)" if tries > 1 else ""
            return "ERROR", f"ssh exit {code}{after}: {output.strip()[-200:]}", seconds
        return "ERROR", f"the remote shell did not report (exit {code}): {output.strip()[-200:]!r}", seconds

    def sleep_once(self, facts):
        """The ledger's owner-free sleep read-back: pmset sleepnow with a timer wake 90 s out. The pad must suspend
        once more and come back in the same boot."""
        before = int(facts.get("suspends") or 0)
        self.ssh("pmset relative wake 90 && pmset sleepnow", 20, sudo=True)
        wait = float(os.environ.get("REGRESS_SLEEP_WAIT_S", 240))
        deadline = time.monotonic() + wait
        while time.monotonic() < deadline:
            time.sleep(min(5, wait / 4))
            code, output = self.ssh(SLEEP_PROBE, 10)
            name, _, suspends = output.strip().partition(" ")
            if code != 0 or not BOOT.fullmatch(name):
                continue   # asleep, or ssh not back yet
            if name != facts.get("session"):
                self.sleep_note = f"the pad came back in another boot (boot session {name})"
                return False
            if suspends.isdigit() and int(suspends) > before:
                return True
        self.sleep_note = f"the pad did not suspend within {wait:.0f} s of pmset sleepnow (a sleep assertion holds it: pmset -g assertions)"
        return False

    def exercise(self, facts):
        """--sleep-once. True when the facts were read again after the pad came back."""
        done = self.sleep_once(facts)
        print(f"sleep-once: {'slept and came back in the same boot' if done else self.sleep_note}", flush=True)
        return done


def clean(text):
    return " ".join(str(text).split())[:400]


def main(argv=None):
    parser = argparse.ArgumentParser(prog="run-regress.py", description="Run the tablet regression read-backs of checks.tsv.")
    parser.add_argument("pad", help="a unit label of the installer (pad1, pad2, a registry label)")
    parser.add_argument("--checks", type=Path, default=HERE / "checks.tsv")
    parser.add_argument("--out", type=Path, help="where regress.tsv and ssh.log go (default: a new temporary folder)")
    parser.add_argument("--only", action="append", metavar="SUBSTR", help="run only the rows whose id contains SUBSTR")
    parser.add_argument("--sleep-once", action="store_true",
                        help="first sleep the pad once with a timer wake 90 s out (the ledger's owner-free sleep read-back)")
    parser.add_argument("--quick", action="store_true", help="leave out the rows marked slow (opts: slow)")
    args = parser.parse_args(argv)
    out = args.out or Path(tempfile.mkdtemp(prefix=f"regress-{args.pad}-"))
    out.mkdir(parents=True, exist_ok=True)
    try:
        checks = load_checks(args.checks)
        selected = [c for c in checks if c.owner_free and (not args.only or any(s in c.id for s in args.only))]
        regress = Regress(args.pad, out)
    except (ConfigError, OSError) as error:
        return stop(error)
    failures = regress.errors + (ConfigError, OSError, ValueError, KeyError, subprocess.SubprocessError)
    results = []
    try:
        regress.run.configure_ssh(needs_sudo=any(c.root for c in selected))
        facts = regress.facts()
        session = facts.get("session", "")
        if args.sleep_once:
            if regress.exercise(facts):
                facts = regress.facts()
        for check in selected:
            uptime_prefix = "uptime" if check.command == CLOCK_READ else "uptime<="
            if any(need.startswith(uptime_prefix) for need in check.needs):
                facts = regress.facts()   # preflight before opening the row's SSH connection
            missing = [need for need in check.needs if need_missing(need, facts)]
            if "slept" in check.needs and "another boot" in regress.sleep_note:
                status, detail, seconds = "FAIL", regress.sleep_note, 0.0
            elif args.quick and check.slow:
                status, detail, seconds = "SKIP", "needs: a full run (--quick leaves the slow rows out)", 0.0
            elif missing:
                status, detail, seconds = "SKIP", "needs: " + ", ".join(missing), 0.0
            else:
                status, detail, seconds = regress.read(check)
            results.append((check, status, detail, seconds))
            print(f"{status:<7} {check.id:<30} row {check.ledger}: {clean(detail)}", flush=True)
        after = regress.facts()
        same = bool(session) and after.get("session") == session
        results.append((BOOT_ROW, "PASS" if same else "FAIL", "the same boot session answered at the end" if same
                        else f"the boot session changed during the run ({session} then {after.get('session', 'none')})", 0.0))
    except failures as error:
        return stop(error)
    finally:
        regress.close()
        for what, tries, recovered in regress.retried:
            print(f"ssh-retry {what}: {'answered on try' if recovered else 'no answer after'} {tries}", flush=True)
    return report(out, args, facts, results, checks)


BOOT_ROW = argparse.Namespace(id="boot-same", ledger="run")   # the run's own row: one boot session from start to end


def stop(error):
    print(f"STOP: {error}", file=sys.stderr)
    return 2


def report(out, args, facts, results, checks):
    """regress.tsv, the summary lines and the exit status."""
    counts = {status: 0 for status in ("PASS", "FAIL", "SKIP", "TIMEOUT", "ERROR")}
    with (out / "regress.tsv").open("w") as handle:
        handle.write(f"# pad={args.pad} checks={args.checks.name} host_now={int(time.time())}\n")
        for key in ("uuid", "session", "boot", "now", "dpu", "idle", "suspends", "vp09", "aerial"):
            if facts.get(key):
                handle.write(f"# {key}={facts[key]}\n")
        handle.write("id\tledger\tstatus\tseconds\tdetail\n")
        for check, status, detail, seconds in results:
            counts[status] += 1
            handle.write(f"{check.id}\t{check.ledger}\t{status}\t{seconds}\t{clean(detail)}\n")
    failed = counts["FAIL"] + counts["TIMEOUT"] + counts["ERROR"]
    print(f"regress {args.pad}: uuid {facts.get('uuid', '?')}, boot session {facts.get('session', '?')}, "
          f"display {'on' if 'display=on' in facts.get('dpu', '') else 'off'}", flush=True)
    print(f"RESULT {'FAIL' if failed else 'PASS'} (PASS={counts['PASS']} FAIL={counts['FAIL']} SKIP={counts['SKIP']} "
          f"TIMEOUT={counts['TIMEOUT']} ERROR={counts['ERROR']}; {sum(not c.owner_free for c in checks)} attended rows not run; "
          f"TSV {out / 'regress.tsv'})", flush=True)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
