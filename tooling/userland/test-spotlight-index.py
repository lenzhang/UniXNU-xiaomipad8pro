#!/usr/bin/env python3
"""Host unit tests for piano-spotlight-index.sh (strictly offline, stub launchctl/mdutil/pmset).

Since 2026-12-09 (defaults audit row A20) the unit enables and loads the indexer jobs and writes nothing else: no `mdutil -i`,
whatever the power source and whatever a volume's flag says. The owner's own `mdutil -i off` (the stub runs it as the owner would)
stands across the unit's boot runs; a flag that is on is never turned off.
"""
import json
import os
import shutil
import subprocess
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
SCRIPT = HERE / "piano-spotlight-index.sh"
LABELS = ["com.apple.metadata.mds", "com.apple.metadata.mds.index", "com.apple.metadata.mds.scan"]
VOLUMES = ["/", "/System/Volumes/Data"]
AC = "Now drawing from 'AC Power'"
BATTERY = "Now drawing from 'Battery Power'"

# The unit's limits: it may only enable/bootstrap the indexers and read `mdutil -s`; never a disable, never `mdutil -i` (on or off),
# never a re-index or an erase, never a read of the power source.
FORBIDDEN = ("disable", "bootout", "mdutil -i", "mdutil -E", "mdutil -X", "mdutil -a", "mdutil -d", "killall", "pkill", "pmset")

LAUNCHCTL_STUB = r'''#!/usr/bin/env python3
import json, os, sys
from pathlib import Path

db_path = Path(os.environ["STUB_DB"])
db = json.loads(db_path.read_text())
args = sys.argv[1:]
db["calls"].append(" ".join(args))

def save():
    db_path.write_text(json.dumps(db, indent=2, sort_keys=True))

cmd, target = args[0], args[1] if len(args) > 1 else ""
dom, _, lbl = target.partition("/")

if cmd == "enable":
    if dom not in db["domains"]:
        sys.exit(125)
    db["enabled"].setdefault(dom, {})[lbl] = True
    save(); sys.exit(0)
if cmd == "print":
    save()
    if dom not in db["domains"] or (lbl and lbl not in db["loaded"].get(dom, [])):
        sys.exit(113)
    print(f"{target} = {{ state = running }}"); sys.exit(0)
if cmd == "bootstrap":
    plist = Path(args[2])
    lbl = plist.stem
    if dom not in db["domains"] or not plist.is_file():
        sys.exit(5)
    if lbl not in db["loaded"].setdefault(dom, []):
        db["loaded"][dom].append(lbl); save()
    sys.exit(0)
sys.exit(2)
'''

MDUTIL_STUB = r'''#!/usr/bin/env python3
import json, os, sys
from pathlib import Path

db_path = Path(os.environ["STUB_DB"])
db = json.loads(db_path.read_text())
args = sys.argv[1:]
db["calls"].append(" ".join(args))

def save():
    db_path.write_text(json.dumps(db, indent=2, sort_keys=True))

if args[:1] == ["-s"]:
    v = args[1]
    print("Indexing enabled." if db["volumes"].get(v, False) else "Indexing disabled.")
    save(); sys.exit(0)
if args[:2] == ["-i", "on"]:
    if db.get("fail_i_on"):
        save(); sys.exit(1)
    db["volumes"][args[2]] = True
    save(); sys.exit(0)
if args[:2] == ["-i", "off"]:
    db["volumes"][args[2]] = False
    save(); sys.exit(0)
sys.exit(2)
'''

PMSET_STUB = r'''#!/usr/bin/env python3
import json, os, sys
from pathlib import Path

db_path = Path(os.environ["STUB_DB"])
db = json.loads(db_path.read_text())
db["calls"].append(" ".join(sys.argv[1:]))
if sys.argv[1:] == ["-g", "batt"]:
    print(db["power"]); sys.exit(0)
sys.exit(2)
'''


class Harness:
    def __init__(self, tmp: Path):
        self.root = tmp / "root"
        self.bin = tmp / "bin"
        self.bin.mkdir()
        (self.root / "System/Library/LaunchDaemons").mkdir(parents=True)
        for l in LABELS:
            (self.root / "System/Library/LaunchDaemons" / f"{l}.plist").write_text("<plist/>")
        for name, body in (("launchctl", LAUNCHCTL_STUB), ("mdutil", MDUTIL_STUB), ("pmset", PMSET_STUB),
                           ("logger", "#!/bin/sh\nexit 0\n")):
            p = self.bin / name
            p.write_text(body)
            p.chmod(0o755)
        self.db_path = tmp / "db.json"
        self.reset_db()

    def reset_db(self, *, power=AC, volumes=None, loaded=None, domains=("system",), daemons=None):
        data = {
            "domains": list(domains),
            "enabled": {},
            "loaded": {d: list(loaded or []) for d in domains},
            "volumes": volumes if volumes is not None else {v: False for v in VOLUMES},
            "power": power,
            "calls": [],
        }
        self.db_path.write_text(json.dumps(data, indent=2))
        for l in LABELS:
            f = self.root / "System/Library/LaunchDaemons" / f"{l}.plist"
            if daemons is not None and l not in daemons:
                f.unlink()

    def power(self, text):
        db = self.db()
        db["power"] = text
        self.db_path.write_text(json.dumps(db))

    def calls(self):
        return json.loads(self.db_path.read_text())["calls"]

    def db(self):
        return json.loads(self.db_path.read_text())

    def env(self):
        env = dict(os.environ)
        env["PATH"] = f"{self.bin}:/usr/bin:/bin"
        env["PIANO_USERLAND_ROOT"] = str(self.root)
        env["STUB_DB"] = str(self.db_path)
        return env

    def run(self, *args):
        return subprocess.run(["/bin/sh", str(SCRIPT), *args], env=self.env(), capture_output=True, text=True, timeout=45)

    def owner(self, *args):
        """What the owner does by hand: `mdutil -i off VOLUME` (through the stub, not the unit)."""
        r = subprocess.run([str(self.bin / "mdutil"), *args], env=self.env(), capture_output=True, text=True, timeout=45)
        assert r.returncode == 0, r.stderr

    @property
    def marker(self):
        return self.root / "private/var/db/piano-userland/spotlight-index/init.deferred"

    @property
    def state(self):
        return self.root / "private/var/db/piano-userland/spotlight-index"

    def limits(self, since=0):
        """Every call since index SINCE is within the unit's limits, and none of them is an mdutil write or a power read."""
        calls = self.calls()[since:]
        for c in calls:
            for f in FORBIDDEN:
                assert f not in c, (f, c)
            if c.startswith("mdutil"):
                assert c.startswith("-s "), c
        return calls


def run_tests():
    r = subprocess.run(["/bin/sh", "-n", str(SCRIPT)], capture_output=True, text=True)
    assert r.returncode == 0, f"/bin/sh -n failed: {r.stderr}"
    if shutil.which("dash"):
        r = subprocess.run(["dash", "-n", str(SCRIPT)], capture_output=True, text=True)
        assert r.returncode == 0, f"dash -n failed: {r.stderr}"

    with tempfile.TemporaryDirectory(prefix="test-spotlight-index-") as td:
        h = Harness(Path(td))

        # 1. The seed's state (indexing off everywhere, indexers disabled and unloaded), AC: the jobs are enabled and loaded, and the
        #    volume flags are not the unit's to turn on (they are macOS's and the owner's).
        r = h.run()
        assert r.returncode == 0, r.stdout + r.stderr
        db = h.db()
        for l in LABELS:
            assert db["enabled"]["system"].get(l) is True, l
            assert l in db["loaded"]["system"], l
        assert all(db["volumes"][v] is False for v in VOLUMES), db["volumes"]
        boots = [c for c in h.calls() if c.startswith("bootstrap")]
        assert sorted(c.rsplit("/", 1)[-1][:-6] for c in boots) == sorted(LABELS), boots
        assert not [c for c in h.calls() if c.startswith("-i")], h.calls()
        h.limits()
        log = (h.state / "log").read_text()
        assert "the volumes' indexing flags not touched" in log and "mdutil -i on" not in log, log

        # 2. The next boot (idempotent second run): no bootstrap again, still no mdutil -i.
        before = list(h.calls())
        r2 = h.run()
        assert r2.returncode == 0, r2.stdout + r2.stderr
        after = h.calls()
        new = after[len(before):]
        assert not [c for c in new if c.startswith("bootstrap")], new
        assert not [c for c in new if c.startswith("-i")], new
        assert all(h.db()["volumes"][v] is False for v in VOLUMES)

        # 3. The owner turned indexing off on both volumes: every later boot run leaves it off, on AC and on battery.
        h.reset_db(volumes={"/": True, "/System/Volumes/Data": True})
        h.run()
        h.owner("-i", "off", "/System/Volumes/Data")
        h.owner("-i", "off", "/")
        n = len(h.calls())
        for power in (AC, BATTERY, AC):
            h.power(power)
            r3 = h.run()
            assert r3.returncode == 0, r3.stdout + r3.stderr
            assert all(h.db()["volumes"][v] is False for v in VOLUMES), h.db()["volumes"]
        h.limits(n)   # the unit ran no mdutil -i and did not read the power source after the owner's choice

        # 4. Indexing on (the owner's or macOS's own state) is never turned off: on battery too.
        h.reset_db(power=BATTERY, volumes={v: True for v in VOLUMES})
        r4 = h.run()
        assert r4.returncode == 0, r4.stdout + r4.stderr
        assert all(h.db()["volumes"][v] is True for v in VOLUMES), h.db()["volumes"]
        h.limits()

        # 5. A missing job file is skipped without failing the run.
        h.reset_db(daemons=[LABELS[1]])
        r5 = h.run()
        assert r5.returncode == 0, r5.stdout + r5.stderr
        assert LABELS[0] not in h.db()["loaded"]["system"]
        assert LABELS[1] in h.db()["loaded"]["system"]
        assert h.db()["enabled"]["system"][LABELS[0]] is True

        # 6. --status changes nothing: three prints and two -s reads, and it shows the owner's off.
        h.reset_db(volumes={"/": True, "/System/Volumes/Data": False})
        calls_before = len(h.calls())
        r6 = h.run("--status")
        assert r6.returncode == 0 and "com.apple.metadata.mds" in r6.stdout
        assert len(h.calls()) == calls_before + 5
        assert "/System/Volumes/Data: Indexing disabled." in r6.stdout and "/: Indexing enabled." in r6.stdout, r6.stdout
        assert "battery-saver" not in r6.stdout and "deferred" not in r6.stdout
        h.limits(calls_before)

        # 7. The kill switch changes nothing.
        h.state.mkdir(parents=True, exist_ok=True)
        (h.state / "off").touch()
        h.reset_db()
        calls_before = len(h.calls())
        r7 = h.run()
        assert r7.returncode == 0, r7.stdout + r7.stderr
        assert "kill switch" in (h.state / "log").read_text(), (h.state / "log").read_text()
        assert h.calls()[calls_before:] == [], h.calls()[calls_before:]

        # 8. An earlier version's deferred-init marker names volumes whose flag it meant to turn on: it is dropped, never acted on.
        h.marker.parent.mkdir(parents=True, exist_ok=True)
        h.marker.write_text("/\n/System/Volumes/Data\n")
        (h.state / "off").unlink()
        h.reset_db()
        r8 = h.run()
        assert r8.returncode == 0, r8.stdout + r8.stderr
        assert not h.marker.exists(), "the deferred-init marker must be dropped"
        assert all(h.db()["volumes"][v] is False for v in VOLUMES), h.db()["volumes"]
        h.limits()

        # 9. With the kill switch on a run changes nothing at all, the stale marker included.
        h.marker.write_text("/System/Volumes/Data\n")
        (h.state / "off").touch()
        calls_before = len(h.calls())
        r9 = h.run()
        assert r9.returncode == 0, r9.stdout + r9.stderr
        assert h.marker.exists() and h.calls()[calls_before:] == [], h.calls()[calls_before:]
        (h.state / "off").unlink()

        # 10. A usage error.
        assert h.run("--bogus").returncode == 2

    print("ALL 10 HOST UNIT TESTS PASSED (piano-spotlight-index.sh)")


if __name__ == "__main__":
    run_tests()
