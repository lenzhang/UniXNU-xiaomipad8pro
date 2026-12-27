#!/usr/bin/env python3
"""Host unit tests for piano-swap-vm (docs/swap.md): stub diskutil, sysctl, mount, umount, logger and sleep; the real plutil
reads the stub's plists. --real-apfs adds the opt-in run on a fresh APFS disk image (hdiutil, the real diskutil)."""
import hashlib
import json
import os
import plistlib
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
SCRIPT = HERE / "piano-swap-vm"
TASKS = HERE / "startup-jobs/tasks.h"
REAL = "--real-apfs" in sys.argv
PREFIX = "/System/Volumes/VM/swapfile"
FALLBACK = "/private/var/vm/swapfile"
failures = []


def check(ok, what):
    print(("ok   " if ok else "FAIL ") + what)
    if not ok:
        failures.append(what)


DISKUTIL = r'''import json, os, plistlib, sys
from pathlib import Path
db_path = Path(os.environ["SWAPVM_DB"])
db = json.loads(db_path.read_text())
args = sys.argv[1:]
db["calls"].append(["diskutil", *args])


def save():
    db_path.write_text(json.dumps(db))


if args[:2] == ["info", "-plist"] and args[2] == "/System/Volumes/Data" and db["data_mounted"] and db["diskutil_ready"]:
    sys.stdout.buffer.write(plistlib.dumps({"APFSContainerReference": db["container"], "MountPoint": "/System/Volumes/Data",
                                            "FilesystemType": "apfs", "DeviceIdentifier": db["container"] + "s1"}))
    save()
    sys.exit(0)
if args[:3] == ["apfs", "list", "-plist"] and args[3] == db["container"]:
    volumes = [{"DeviceIdentifier": v["dev"], "APFSVolumeUUID": v["uuid"], "Name": v["name"], "Roles": v["roles"],
                "CapacityQuota": v["quota"]} for v in db["volumes"]]
    sys.stdout.buffer.write(plistlib.dumps({"Containers": [{"ContainerReference": db["container"], "CapacityCeiling": db["ceiling"],
                                                            "CapacityFree": 4096, "Volumes": volumes}]}))
    save()
    sys.exit(0)
if args[:2] == ["apfs", "addVolume"]:
    if db["add_fail"]:
        print(db["add_fail"], file=sys.stderr)
        save()
        sys.exit(1)
    dev = "%ss%d" % (db["container"], db["next_slice"])
    quota = int(args[args.index("-quota") + 1]) if "-quota" in args else 0
    db["next_slice"] += 1
    db["volumes"].append({"dev": dev, "uuid": "AAAAAAAA-0000-4000-8000-%012d" % db["next_slice"], "name": args[4],
                          "roles": [db["role_names"].get(args[args.index("-role") + 1], "?")], "quota": quota})
    save()
    print("Created new APFS Volume " + dev)
    sys.exit(0)
save()
sys.exit(2)
'''

SYSCTL = r'''import json, os, sys
from pathlib import Path
db_path = Path(os.environ["SWAPVM_DB"])
db = json.loads(db_path.read_text())
args = sys.argv[1:]
db["calls"].append(["sysctl", *args])


def save():
    db_path.write_text(json.dumps(db))


if args[:1] == ["-w"]:
    name, value = args[1].split("=", 1)
    save()
    assert name == "vm.swapfileprefix", args
    if db["sysctl_fail"]:
        sys.exit(1)
    db["prefix"] = value
    save()
    print(name + " -> " + value)
    sys.exit(0)
if args[:1] == ["-n"]:
    name = args[1]
    if name == "hw.memsize":
        print(db["memsize"])
    elif name == "machdep.piano_data_io":
        if db["data_io"] is None:
            print("sysctl: unknown oid 'machdep.piano_data_io'", file=sys.stderr)
            save()
            sys.exit(1)
        print(db["data_io"])
    elif name == "vm.swapfileprefix":
        print(db["prefix"])
    elif name == "vm.swapusage":
        if db["swapusage_fail"]:
            print("sysctl: cannot read vm.swapusage", file=sys.stderr)
            save()
            sys.exit(1)
        total = db["swap_total_mib"]
        print("total = %.2fM  used = 0.00M  free = %.2fM  (encrypted)" % (total, total))
    elif name == "kern.bootsessionuuid":
        print(db["boot"])
    else:
        save()
        sys.exit(1)
    save()
    sys.exit(0)
save()
sys.exit(2)
'''

MOUNT = r'''import json, os, sys
from pathlib import Path
db_path = Path(os.environ["SWAPVM_DB"])
db = json.loads(db_path.read_text())
args = sys.argv[1:]
db["calls"].append(["mount", *args])
root = os.environ.get("PIANO_SWAPVM_ROOT", "")


def save():
    db_path.write_text(json.dumps(db))


if not args:
    print("\n".join(db["mounts"]))
    save()
    sys.exit(0)
assert args[:3] == ["-t", "apfs", "-o"], args
assert args[5].startswith(root), args
if db["mount_fail"]:
    save()
    sys.exit(16)
db["mounts"].append("%s on %s (%s, local, %s)" % (args[4], args[5][len(root):], args[1], args[3]))
save()
sys.exit(0)
'''

UMOUNT = r'''import json, os, sys
from pathlib import Path
db_path = Path(os.environ["SWAPVM_DB"])
db = json.loads(db_path.read_text())
args = sys.argv[1:]
db["calls"].append(["umount", *args])
root = os.environ.get("PIANO_SWAPVM_ROOT", "")
assert len(args) == 1 and args[0].startswith(root), args
where = args[0][len(root):]
if db["umount_fail"]:
    db_path.write_text(json.dumps(db))
    sys.exit(8)
where = args[0][len(root):]
before = len(db["mounts"])
db["mounts"] = [line for line in db["mounts"] if line.split(" on ")[1].split(" (")[0] != where]
db_path.write_text(json.dumps(db))
sys.exit(0 if len(db["mounts"]) < before else 1)
'''


class Rig:
    """A scratch root (standing for /), the stub commands, and the one JSON file they keep their state in."""

    def __init__(self, tmp: Path):
        self.root = tmp / "root"
        self.bin = tmp / "bin"
        self.bin.mkdir(parents=True)
        self.db_path = tmp / "db.json"
        self.state = self.root / "private/var/db/piano-swap-vm"
        self.status = self.root / "private/var/run/piano-swap-vm.status"
        self.vm = self.root / "System/Volumes/VM"
        (self.root / "System/Volumes/Data").mkdir(parents=True)
        self.vm.mkdir()
        (self.root / "private/var/run").mkdir(parents=True)
        for name, body in (("diskutil", DISKUTIL), ("sysctl", SYSCTL), ("mount", MOUNT), ("umount", UMOUNT)):
            path = self.bin / name
            path.write_text("#!" + sys.executable + "\n" + body)
            path.chmod(0o755)
        for name in ("logger", "sleep"):
            path = self.bin / name
            path.write_text("#!/bin/sh\nexit 0\n")
            path.chmod(0o755)
        self.reset()

    def reset(self, **changes):
        data = {"boot": "00000000-0000-4000-8000-000000000001", "memsize": 13954449408, "ceiling": 200 * 2**30,
                "data_mounted": True, "diskutil_ready": True, "data_io": "mode=concurrent depth=8 store_rd=0/0us store_state=2",
                "prefix": PREFIX, "swap_total_mib": 0, "swapusage_fail": False, "sysctl_fail": False, "container": "disk9", "next_slice": 2,
                "role_names": {"V": "VM"}, "volumes": [], "mount_fail": False, "umount_fail": False, "add_fail": "", "calls": [],
                "mounts": ["/dev/disk9s1 on /System/Volumes/Data (apfs, local, journaled, nobrowse)"]}
        data.update(changes)
        self.db_path.write_text(json.dumps(data))

    @property
    def db(self):
        return json.loads(self.db_path.read_text())

    def volume(self, dev="disk9s2", uuid="AAAAAAAA-0000-4000-8000-000000000002", roles=("VM",), name="VM"):
        db = self.db
        db["volumes"].append({"dev": dev, "uuid": uuid, "name": name, "roles": list(roles), "quota": 0})
        self.db_path.write_text(json.dumps(db))

    def env(self, **changes):
        env = {**os.environ, "PIANO_SWAPVM_PATH": f"{self.bin}:{os.environ['PATH']}", "SWAPVM_DB": str(self.db_path),
               "PIANO_SWAPVM_ROOT": str(self.root), "PIANO_SWAPVM_ASROOT": "1", "PIANO_SWAPVM_PERIOD": "1", "PIANO_SWAPVM_WAIT": "0"}
        env.update(changes)
        return env

    def run(self, *args, shell="/bin/sh", **changes):
        result = subprocess.run([shell, str(SCRIPT), *args], env=self.env(**changes), capture_output=True, text=True, timeout=60)
        return result.returncode, result.stdout + result.stderr

    def calls(self, *names):
        return [call[:len(names) + 1] for call in self.db["calls"] if call[0] == names[0]]

    def added(self):
        return [call for call in self.db["calls"] if call[:3] == ["diskutil", "apfs", "addVolume"]]

    def mount_calls(self):
        """The mount commands that mount (not the reads of the table)."""
        return [call for call in self.db["calls"] if call[0] == "mount" and len(call) > 1]

    def mounts(self):
        return self.db["mounts"]

def line(out):
    """The one result line of a run."""
    return out.strip().splitlines()[-1] if out.strip() else ""


def recorded(out):
    """That line as the status file keeps it (without the "piano-swap-vm: " prefix)."""
    return line(out).removeprefix("piano-swap-vm: ")


def writes(rig):
    return [call for call in rig.db["calls"] if call[:2] == ["sysctl", "-w"]]


def install_tests(tmp):
    print("1. the installer's step: the volume added once")
    rig = Rig(tmp / "install")
    rc, out = rig.run("--install")
    check(rc == 0 and line(out) == "piano-swap-vm: volume: /dev/disk9s2 (AAAAAAAA-0000-4000-8000-000000000003; added) in the pool disk9; "
          "the job mounts it at /System/Volumes/VM", f"--install on a pool without the volume adds it: {line(out)}")
    check(rig.added() == [["diskutil", "apfs", "addVolume", "disk9", "APFS", "VM", "-role", "V", "-nomount"]],
          f"one addVolume, role V, not mounted: {rig.added()}")
    check((rig.state / "volume").read_text().split() == ["disk9s2", "AAAAAAAA-0000-4000-8000-000000000003"], "the volume is recorded")
    rc, out = rig.run("--install")
    check(rc == 0 and len(rig.added()) == 1 and "; recorded)" in line(out), f"a second --install adds nothing: {line(out)}")
    rc, out = rig.run("--install", shell="/bin/dash")
    check(rc == 0 and len(rig.added()) == 1, "and a third, under dash, neither")

    print("2. no quota, as on a Mac: none that a pool of 100 GiB would put below the kernel's swap budget")
    for mem_gib, ceiling in ((8, 100 * 2**30), (24, 100 * 2**30), (24, 512 * 2**30)):
        rig = Rig(tmp / f"pool-{mem_gib}-{ceiling >> 30}")
        rig.reset(memsize=mem_gib * 2**30, ceiling=ceiling)
        rc, out = rig.run("--install")
        check(rc == 0 and len(rig.added()) == 1 and rig.db["volumes"][0]["quota"] == 0 and "quota" not in line(out),
              f"{mem_gib} GiB of memory, a pool of {ceiling >> 30} GiB: {rig.db['volumes']}")

    print("3. recorded, adopted, added again, refused, deferred")
    rig = Rig(tmp / "recorded")
    rig.volume()
    rc, out = rig.run("--install")
    check(rc == 0 and not rig.added() and "; adopted (no record of it))" in line(out) and (rig.state / "volume").exists(),
          f"a VM volume that is there without a record is adopted, not added again: {line(out)}")
    rc, out = rig.run("--install")
    check(rc == 0 and "; recorded)" in line(out) and not rig.added(), "then recorded")
    rig.db_path.write_text(json.dumps({**rig.db, "volumes": []}))   # a store rollback: the volume is gone, the record stays
    rc, out = rig.run("--install")
    check(rc == 0 and len(rig.added()) == 1 and "; added)" in line(out), f"the recorded volume gone: added again: {line(out)}")
    rig = Rig(tmp / "norole")
    rig.volume(roles=())
    rc, out = rig.run("--install")
    check(rc == 1 and not rig.added() and line(out).startswith("piano-swap-vm: refused: a volume named VM without the VM role"),
          f"a volume named VM without the role is not adopted: {line(out)}")
    rig = Rig(tmp / "twice")
    rig.volume()
    rig.volume("disk9s3", "AAAAAAAA-0000-4000-8000-000000000009")
    rc, out = rig.run("--install")
    check(rc == 1 and not rig.added(), f"two volumes named VM: refused ({line(out)})")
    rig = Rig(tmp / "addfail")
    rig.reset(add_fail="Could not add volume: -69830")
    rc, out = rig.run("--install")
    check(rc == 1 and line(out).startswith("piano-swap-vm: refused: addVolume: Could not add volume: -69830"), f"addVolume fails: refused ({line(out)})")
    for name, changes, want in (("nomount", {"data_mounted": False, "mounts": []}, "deferred: /System/Volumes/Data is not mounted yet"),
                                ("nodiskutil", {"diskutil_ready": False}, "deferred: diskutil does not answer"),
                                ("volatile", {"data_io": "mode=single-gate store_state=7"}, "nothing: Data is volatile"),
                                ("degraded", {"data_io": "mode=single-gate store_state=5"}, "nothing: Data is volatile or degraded"),
                                ("unknown", {"data_io": None}, "nothing: machdep.piano_data_io is absent")):
        rig = Rig(tmp / name)
        rig.reset(**changes)
        rc, out = rig.run("--install")
        check(rc == 3 and not rig.added() and want in line(out), f"--install with {name} Data: exit 3, nothing added ({line(out)})")

    print("4. the job: the volume mounted at /System/Volumes/VM")
    rig = Rig(tmp / "job")
    rig.volume()
    rc, out = rig.run()
    check(rc == 0 and line(out).startswith("piano-swap-vm: vm-volume: /dev/disk9s2 (AAAAAAAA-0000-4000-8000-000000000002; adopted (no record of it)) "
          "mounted at /System/Volumes/VM (now) after 0 s; vm.swapfileprefix the kernel default"), f"the pass: {line(out)}")
    check(["mount", "-t", "apfs", "-o", "noexec,noatime,nobrowse", "/dev/disk9s2", str(rig.vm)] in rig.db["calls"] and
          rig.mounts()[-1] == "/dev/disk9s2 on /System/Volumes/VM (apfs, local, noexec,noatime,nobrowse)",
          f"mounted with Apple's options: {rig.mount_calls()}")
    check(not writes(rig) and not (rig.vm / ".piano-swap-vm-probe").exists(), "the prefix untouched, the probe file gone")
    check(rig.status.read_text().splitlines() == ["00000000-0000-4000-8000-000000000001", recorded(out)], "the status file: this boot, then the line")
    rc, out = rig.run()
    check(rc == 0 and len(rig.mount_calls()) == 1 and "(already)" in line(out)
          and "; recorded)" in line(out), f"a second pass: already mounted, nothing written again ({line(out)})")
    rig = Rig(tmp / "job-add")
    rc, out = rig.run()
    check(rc == 0 and len(rig.added()) == 1 and "; added) mounted at" in line(out),
          f"a pass with no volume yet adds it, then mounts ({line(out)})")
    rig = Rig(tmp / "elsewhere")
    rig.reset(mounts=[*rig.mounts(), "/dev/disk9s2 on /Volumes/VM (apfs, local, journaled, nobrowse)"])
    rig.volume()
    rc, out = rig.run()
    check(rc == 0 and ["umount", str(rig.root) + "/Volumes/VM"] in rig.db["calls"] and rig.mounts()[-1].startswith("/dev/disk9s2 on /System/Volumes/VM")
          and not any(" /Volumes/VM (" in m for m in rig.mounts()), f"DiskArbitration's mount elsewhere is undone, then ours ({line(out)})")

    print("5. the fallback: no usable volume, the prefix to the Data volume")
    rig = Rig(tmp / "fallback")
    rig.reset(add_fail="Could not add volume: -69830")
    rc, out = rig.run()
    check(rc == 0 and line(out).startswith("piano-swap-vm: fallback: no VM volume (addVolume: Could not add volume: -69830): "
          "vm.swapfileprefix=/private/var/vm/swapfile (on Data) after 0 s"), f"addVolume fails: the fallback ({line(out)})")
    check(rig.db["prefix"] == FALLBACK and (rig.state / "fallback.boot").read_text().strip() == rig.db["boot"] and
          not rig.mount_calls() and rig.status.read_text().splitlines()[1] == recorded(out),
          f"set once, recorded for this boot: {rig.db['prefix']}")
    rc, out = rig.run()
    check(rc == 0 and len(writes(rig)) == 1 and "is already /private/var/vm/swapfile" in line(out), f"a second pass keeps it, writes nothing ({line(out)})")
    for name, changes, why in (("mountfails", {"mount_fail": True}, "mount /dev/disk9s2 at /System/Volumes/VM failed"),
                               ("busy", {"umount_fail": True}, "the volume is mounted at /Volumes/VM and would not unmount"),
                               ("foreign", {}, "another file system (/dev/disk9s9) is mounted at /System/Volumes/VM: left alone")):
        rig = Rig(tmp / name)
        changes = dict(changes)
        if name == "busy":
            changes["mounts"] = [*rig.mounts(), "/dev/disk9s2 on /Volumes/VM (apfs, local, nobrowse)"]
        if name == "foreign":
            changes["mounts"] = [*rig.mounts(), "/dev/disk9s9 on /System/Volumes/VM (apfs, local, nobrowse)"]
        rig.reset(**changes)
        rig.volume()
        rc, out = rig.run()
        check(rc == 0 and rig.db["prefix"] == FALLBACK and line(out) == f"piano-swap-vm: fallback: no VM volume ({why}): "
              f"vm.swapfileprefix=/private/var/vm/swapfile (on Data) after 0 s; the kernel default again at the next boot",
              f"{name}: the fallback ({line(out)})")
        if name == "foreign":
            check(any(m.startswith("/dev/disk9s9 on /System/Volumes/VM") for m in rig.mounts()) and
                  not rig.mount_calls(), "what is mounted there by another owner is left alone")
    rig = Rig(tmp / "readonly")
    rig.volume()
    rig.vm.chmod(0o555)
    rc, out = rig.run()
    rig.vm.chmod(0o755)
    check(rc == 0 and rig.db["prefix"] == FALLBACK and "is not writable)" in line(out),
          f"a volume that cannot be written: the fallback ({line(out)})")
    rig = Rig(tmp / "job-nodiskutil")
    rig.reset(diskutil_ready=False)
    rc, out = rig.run()
    check(rc == 0 and rig.db["prefix"] == FALLBACK and "(diskutil does not answer for /System/Volumes/Data)" in line(out),
          f"diskutil never answers: the fallback ({line(out)})")

    print("6. never: a swap file exists, a RAM disk, a store that refuses writes, no Data volume")
    rig = Rig(tmp / "swapinuse")
    rig.reset(add_fail="Could not add volume: -69830", swap_total_mib=512)
    rc, out = rig.run()
    check(rc == 0 and rig.db["prefix"] == PREFIX and not (rig.state / "fallback.boot").exists() and
          line(out) == "piano-swap-vm: none: no VM volume (addVolume: Could not add volume: -69830) and vm.swapfileprefix stays "
          "/System/Volumes/VM/swapfile: a swap file exists under /System/Volumes/VM/swapfile: the prefix left alone",
          f"a swap file exists: the prefix is not written ({line(out)})")
    rig = Rig(tmp / "sysctlfail")
    rig.reset(add_fail="Could not add volume: -69830", sysctl_fail=True)
    rc, out = rig.run()
    check(rc == 0 and line(out).endswith("stays /System/Volumes/VM/swapfile: sysctl vm.swapfileprefix=/private/var/vm/swapfile failed"),
          f"the kernel did not take it ({line(out)})")
    rig = Rig(tmp / "fallbackinuse")
    rig.reset(prefix=FALLBACK, swap_total_mib=512)
    rig.volume()
    (rig.state).mkdir(parents=True)
    (rig.state / "fallback.boot").write_text(rig.db["boot"] + "\n")
    rc, out = rig.run()
    full = rig.status.read_text().splitlines()[1]
    check(rc == 0 and not writes(rig) and (rig.state / "fallback.boot").exists() and
          full.endswith("vm.swapfileprefix left at /private/var/vm/swapfile: a swap file exists under /private/var/vm/swapfile: "
                        "the prefix left alone") and line(out) == "piano-swap-vm: " + full[:230],
          f"the volume back with swap in use under the fallback: the prefix stays ({line(out)[-60:]}); the console's copy is bounded")
    rig = Rig(tmp / "restored")
    rig.reset(prefix=FALLBACK)
    rig.volume()
    rig.state.mkdir(parents=True)
    (rig.state / "fallback.boot").write_text(rig.db["boot"] + "\n")
    rc, out = rig.run()
    check(rc == 0 and writes(rig) == [["sysctl", "-w", "vm.swapfileprefix=" + PREFIX]] and not (rig.state / "fallback.boot").exists() and
          "vm.swapfileprefix set back to the default (it was /private/var/vm/swapfile)" in line(out), f"the volume back, no swap file: the default again ({line(out)})")
    for name, changes, want in (("volatile", {"data_io": "mode=single-gate store_state=7"}, "none volatile: Data is the RAM disk of this boot (store state 7)"),
                                ("off", {"data_io": "mode=single-gate store_state=0"}, "none volatile: Data is the RAM disk of this boot (store state 0)"),
                                ("degraded", {"data_io": "mode=single-gate store_state=5"}, "none degraded: the Data store refused a write (store state 5)"),
                                ("unknown", {"data_io": None}, "none unknown: machdep.piano_data_io is absent, so Data may be a RAM disk")):
        rig = Rig(tmp / f"none-{name}")
        rig.reset(**changes)
        rc, out = rig.run()
        check(rc == 0 and not rig.added() and not rig.mount_calls() and not writes(rig) and rig.db["prefix"] == PREFIX and
              line(out) == "piano-swap-vm: " + want + ": no swap volume, no fallback", f"{name} Data: nothing at all ({line(out)})")
    rig = Rig(tmp / "nodata")
    rig.reset(data_mounted=False, mounts=[])
    rc, out = rig.run()
    check(rc == 0 and rig.db["prefix"] == PREFIX and line(out) == "piano-swap-vm: none: /System/Volumes/Data is not mounted after 0 s: nothing set",
          f"no Data volume: no fallback either ({line(out)})")
    rig = Rig(tmp / "notroot")
    rc, out = rig.run(PIANO_SWAPVM_ASROOT="0")
    check(rc == 1 and line(out) == "piano-swap-vm: none: not root" and not rig.added(), f"not root: nothing ({line(out)})")

    print("7. --check: the record of this boot against the mount table and the prefix; nothing written")
    rig = Rig(tmp / "check")
    rig.volume()
    rc, out = rig.run()
    before = rig.status.read_bytes()
    rc, out = rig.run("--check")
    check(rc == 0 and line(out) == "piano-swap-vm: " + before.decode().splitlines()[1] and rig.status.read_bytes() == before,
          f"a vm-volume boot as recorded: 0 ({line(out)})")
    rig.db_path.write_text(json.dumps({**rig.db, "mounts": rig.mounts()[:1]}))
    rc, out = rig.run("--check")
    check(rc == 1 and line(out).endswith("; now nothing at /System/Volumes/VM and vm.swapfileprefix /System/Volumes/VM/swapfile"),
          f"the volume unmounted behind the record: 1 ({line(out)[-90:]})")
    rig.db_path.write_text(json.dumps({**rig.db, "mounts": [*rig.mounts(), "/dev/disk9s2 on /System/Volumes/VM (apfs)"], "prefix": FALLBACK}))
    rc, out = rig.run("--check")
    check(rc == 1 and line(out).endswith("and vm.swapfileprefix /private/var/vm/swapfile"), f"another prefix: 1 ({line(out)[-60:]})")
    rig = Rig(tmp / "check-after-install")
    rig.volume()
    rig.run()
    before = rig.status.read_bytes()
    rig.run("--install")
    rc, out = rig.run("--check")
    check(rig.status.read_bytes() == before and rc == 0 and "vm-volume:" in line(out),
          f"the installer's --install keeps the job's record; --check reads it: 0 ({line(out)[:60]})")
    rig = Rig(tmp / "check-install-only")
    rig.reset(data_io="mode=single-gate store_state=7")
    rig.run("--install")
    rc, out = rig.run("--check")
    check(rc == 3 and "pending" in line(out), f"an --install line alone is no record (r5u9z: 'nothing:' read as a failure): 3 ({line(out)[:60]})")
    rig = Rig(tmp / "check-fallback")
    rig.reset(add_fail="Could not add volume: -69830")
    rig.run()
    rc, out = rig.run("--check")
    check(rc == 0 and "fallback: no VM volume" in line(out), f"a fallback boot: 0 ({line(out)[:60]})")
    rig = Rig(tmp / "check-pending")
    rc, out = rig.run("--check")
    check(rc == 3 and line(out) == "piano-swap-vm: pending: no result recorded for this boot (the job has not finished or did not run)",
          f"no record: 3 ({line(out)})")
    rig.volume()
    rig.run()
    rig.status.write_text("00000000-0000-4000-8000-00000000dead\n" + rig.status.read_text().splitlines()[1] + "\n")
    rc, out = rig.run("--check")
    check(rc == 3 and "the record is of another boot" in line(out), f"a record of another boot: 3 ({line(out)})")
    rig = Rig(tmp / "check-none")
    rig.reset(add_fail="Could not add volume: -69830", swap_total_mib=512)
    rig.run()
    rc, out = rig.run("--check")
    check(rc == 1 and line(out).startswith("piano-swap-vm: none: no VM volume"), f"a run that set nothing: 1 ({line(out)[:50]})")
    rig = Rig(tmp / "check-volatile")
    rig.reset(data_io="mode=single-gate store_state=7")
    rig.run()
    rc, out = rig.run("--check")
    check(rc == 0 and "none volatile:" in line(out), f"a volatile boot, as designed: 0 ({line(out)[:50]})")

    print("8. --rollback: the fallback of this boot undone; the volume stays")
    rig = Rig(tmp / "rollback")
    rig.reset(add_fail="Could not add volume: -69830")
    rig.run()
    rc, out = rig.run("--rollback")
    check(rc == 0 and rig.db["prefix"] == PREFIX and not (rig.state / "fallback.boot").exists() and line(out) ==
          "piano-swap-vm: rolled back: vm.swapfileprefix=/System/Volumes/VM/swapfile; the VM volume, if any, stays", f"rolled back ({line(out)})")
    rc, out = rig.run("--rollback")
    check(rc == 0 and "no fallback to roll back" in line(out), f"nothing left ({line(out)})")
    rig = Rig(tmp / "rollback-inuse")
    rig.reset(add_fail="Could not add volume: -69830")
    rig.run()
    rig.db_path.write_text(json.dumps({**rig.db, "swap_total_mib": 512}))
    rc, out = rig.run("--rollback")
    check(rc == 0 and rig.db["prefix"] == FALLBACK and (rig.state / "fallback.boot").exists() and line(out) ==
          "piano-swap-vm: not rolled back: a swap file exists under /private/var/vm/swapfile: the prefix left alone; "
          "the kernel default is back at the next boot", f"a swap file exists: left, and no failure ({line(out)})")
    rig.db_path.write_text(json.dumps({**rig.db, "boot": "00000000-0000-4000-8000-000000000002"}))
    rc, out = rig.run("--rollback")
    check(rc == 0 and rig.db["prefix"] == FALLBACK and not (rig.state / "fallback.boot").exists() and
          "the fallback was of another boot" in line(out), f"another boot: the record dropped ({line(out)})")

    print("9. the task, the manifest and the script")
    row = TASKS.read_text().split('"com.unixnu.piano-swap-vm"', 1)[1].split("},\n    {", 1)[0]
    check('{"/usr/local/libexec/piano-swap-vm", NULL}' in row and ".flags = AT_LOAD | ONLY_ONCE" in row,
          "one run a boot: a task of the system service (docs/startup-jobs.md)")
    import tomllib
    manifest = tomllib.loads((HERE.parents[1] / "configs/userland.toml").read_text())
    unit = next((u for u in manifest["unit"] if u["name"] == "piano-swap-vm"), None)
    files = {f["dest"]: f for f in (unit or {}).get("file", [])}
    check(unit is not None and unit.get("default_on") is True and files.get("/usr/local/libexec/piano-swap-vm", {}).get("mode") == "0755"
          and all(f.get("build") == "copy" for f in files.values())
          and all((HERE.parents[1] / f["source"]).is_file() for f in files.values()) and len(files) == 1,
          "configs/userland.toml: the unit is on, its script 0755, copied from its source")
    for shell in ("/bin/sh", "/bin/dash"):
        syntax = subprocess.run([shell, "-n", str(SCRIPT)], capture_output=True, text=True)
        check(syntax.returncode == 0, f"{shell} -n: {syntax.stderr.strip() or 'ok'}")
    check("[[" not in SCRIPT.read_text() and "<<<" not in SCRIPT.read_text() and " local " not in SCRIPT.read_text(),
          "the script is POSIX sh (no [[, no here-string, no local)")

STALE_NAMES = ("swapfile0", "swapfile1", "swapfile2", "swapfile3", "swapfile4", "swapfile99")


def stale_files(rig):
    """Legacy plaintext and crash-left swap files in both the VM and the fallback location."""
    fallback = rig.root / "private/var/vm"
    fallback.mkdir(parents=True, exist_ok=True)
    for name in STALE_NAMES:
        (rig.vm / name).write_bytes(b"legacy plaintext memory")
        (fallback / name).write_bytes(b"legacy plaintext memory")
    return fallback


def stale_tests(tmp):
    print("10. stale swap files: legacy plaintext and crash-left files reclaimed while swap is unused")
    rig = Rig(tmp / "stale-vm")
    rig.volume()
    fallback = stale_files(rig)
    rc, out = rig.run()
    check(rc == 0 and line(out).startswith("piano-swap-vm: vm-volume: ") and
          not any((rig.vm / n).exists() for n in STALE_NAMES) and not any((fallback / n).exists() for n in STALE_NAMES),
          f"a VM-volume boot removes swapfile0..4 and swapfile99 in both locations ({line(out)[:50]})")
    rig = Rig(tmp / "stale-fallback")
    rig.reset(add_fail="Could not add volume: -69830")
    fallback = stale_files(rig)
    rc, out = rig.run()
    check(rc == 0 and rig.db["prefix"] == FALLBACK and line(out).startswith("piano-swap-vm: fallback: ") and
          not any((rig.vm / n).exists() for n in STALE_NAMES) and not any((fallback / n).exists() for n in STALE_NAMES),
          f"a fallback boot removes them in both locations too ({line(out)[:50]})")
    for name, changes in (("vm-in-use", {"swap_total_mib": 512}),
                          ("fallback-in-use", {"add_fail": "Could not add volume: -69830", "swap_total_mib": 512}),
                          ("vm-unreadable", {"swapusage_fail": True}),
                          ("fallback-unreadable", {"add_fail": "Could not add volume: -69830", "swapusage_fail": True})):
        rig = Rig(tmp / ("stale-" + name))
        rig.reset(**changes)
        if name.startswith("vm"):
            rig.volume()
        fallback = stale_files(rig)
        rc, out = rig.run()
        check(rc == 0 and all((rig.vm / n).exists() and (fallback / n).exists() for n in STALE_NAMES),
              f"vm.swapusage {name.split('-', 1)[1]}: no stale file is removed ({line(out)[:50]})")
    rig = Rig(tmp / "stale-names")
    rig.volume()
    fallback = stale_files(rig)
    for folder in (rig.vm, fallback):
        (folder / "target").write_text("kept\n")
        (folder / "swapfile0").unlink()
        (folder / "swapfile0").symlink_to("target")
        for name in ("swapfile100", "swapfileX", "keep"):
            (folder / name).write_text("kept\n")
    rc, out = rig.run()
    kept = all((folder / "target").read_text() == "kept\n" and (folder / "swapfile0").is_symlink() and
               all((folder / n).read_text() == "kept\n" for n in ("swapfile100", "swapfileX", "keep"))
               for folder in (rig.vm, fallback))
    gone = all(not (folder / n).exists() for folder in (rig.vm, fallback) for n in STALE_NAMES[1:])
    check(rc == 0 and kept and gone,
          f"symlink swapfile0 and unrelated names (swapfile100, swapfileX, keep) stay; regular swapfile1..4 and 99 go ({line(out)[:50]})")


LAUNCHCTL = r'''import os, sys
from pathlib import Path
state = Path(os.environ["LAUNCHD"])
args = sys.argv[1:]
with (state / "calls").open("a") as handle:
    print(" ".join(args), file=handle)
loaded = set((state / "loaded").read_text().split()) if (state / "loaded").exists() else set()
if args[0] == "print":
    sys.exit(0 if args[1] in loaded else 113)
if args[0] == "print-disabled":
    sys.exit(0)
if args[0] == "bootstrap":
    label = Path(args[1]) / Path(args[2]).stem
    (state / "loaded").write_text(" ".join(sorted(loaded | {str(label)})) + "\n")
    sys.exit(0)
if args[0] == "bootout":
    (state / "loaded").write_text(" ".join(sorted(loaded - {args[1]})) + "\n")
    sys.exit(0)
sys.exit(0 if args[0] == "kickstart" else 2)
'''


class Layer:
    """install.sh's stage for the swap unit alone (or, without it, the empty layer) on a scratch root; the swap stubs are
    on its PATH, so the installer's step runs against the same stand-in tablet as the script tests."""

    def __init__(self, tmp: Path, shell: str):
        self.tmp, self.shell = tmp, shell
        self.rig = Rig(tmp / "swap")
        self.root = tmp / "root"
        self.root.mkdir(parents=True)
        (tmp / "launchd").mkdir()
        (tmp / "bin").mkdir()
        (tmp / "bin/launchctl").write_text("#!" + sys.executable + "\n" + LAUNCHCTL)
        (tmp / "bin/launchctl").chmod(0o755)
        (tmp / "bin/logger").write_text("#!/bin/sh\nexit 0\n")
        self.env = {**os.environ, "PATH": f"{self.rig.bin}:{tmp}/bin:{os.environ['PATH']}", "LAUNCHD": str(tmp / "launchd"),
                    "SWAPVM_DB": str(self.rig.db_path), "PIANO_USERLAND_ROOT": str(self.root), "PIANO_USERLAND_NOCHOWN": "1"}
        self.render(True)

    def render(self, unit=True):
        sys.path.insert(0, str(HERE))
        import stage
        built = []
        for dest, mode, data in ([( "/usr/local/libexec/piano-swap-vm", "0755", SCRIPT.read_bytes())] if unit else []):
            item = {"unit": "piano-swap-vm", "dest": dest, "name": Path(dest).name, "kind": stage.dest_kind(dest),
                    "owner": "root:wheel", "mode": mode, "on": True, "sha256": hashlib.sha256(data).hexdigest()}
            if item["kind"] != "file":
                item["label"] = plistlib.loads(data)["Label"]
            built.append((item, data))
        stage.sync_tree(self.tmp / "stage", stage.staging_tree({"staging": "/private/var/piano/userland"}, built))

    def run(self, mode="--boot"):
        (self.tmp / "launchd/calls").write_text("")
        result = subprocess.run([self.shell, str(self.tmp / "stage/install.sh"), mode], env=self.env,
                                capture_output=True, text=True, timeout=120)
        self.calls = (self.tmp / "launchd/calls").read_text().splitlines()
        return result.returncode, result.stdout + result.stderr


def installer_tests(tmp):
    print("11. install.sh's hook: the installer adds the volume once (the unit's layer on a scratch root)")
    for shell in ("/bin/sh", "/bin/dash"):
        tag = Path(shell).name
        layer = Layer(tmp / f"{tag}-install", shell)
        code, out = layer.run()
        check(code == 0 and "--boot done: ok" in out and len(layer.rig.added()) == 1 and "piano-swap-vm: volume: /dev/disk9s2" in out
              and "; added)" in out, f"{tag}: the first install adds the volume once: {[l for l in out.splitlines() if 'swap' in l]}")
        check((layer.root / "private/var/db/piano-swap-vm/volume").is_file(), f"{tag}: recorded")
        code, out = layer.run("--live")
        check(code == 0 and len(layer.rig.added()) == 1 and "; recorded)" in out and "--live done: ok" in out, f"{tag}: a second install adds nothing")
        code, out = layer.run("--check")
        check(code == 0 and "swap vm: PENDING no result of this boot yet" in out and "--check done: ok" in out, f"{tag}: --check: no record yet is no failure")
        layer.render(False)
        code, out = layer.run("--live")
        check(code == 0 and "piano-swap-vm: no fallback to roll back" in out and not (layer.root / "usr/local/libexec/piano-swap-vm").exists(), f"{tag}: dropped from the manifest: rolled back, its files removed")
        layer = Layer(tmp / f"{tag}-refused", shell)
        layer.rig.volume(roles=())
        code, out = layer.run()
        check(code == 1 and "swap vm: --install exit 1: refused: a volume named VM without the VM role" in out and "--boot done: failed" in out,
              f"{tag}: a refused step fails the install")
        layer = Layer(tmp / f"{tag}-volatile", shell)
        layer.rig.reset(data_io="mode=single-gate store_state=7")
        code, out = layer.run()
        check(code == 0 and "piano-swap-vm: nothing: Data is volatile" in out and not layer.rig.added() and "--boot done: ok" in out,
              f"{tag}: a volatile Data volume: nothing added, no failure")
        layer = Layer(tmp / f"{tag}-deferred", shell)
        layer.rig.reset(diskutil_ready=False)
        code, out = layer.run()
        check(code == 0 and "piano-swap-vm: deferred: diskutil does not answer" in out and not layer.rig.added() and "--boot done: ok" in out,
              f"{tag}: no diskutil yet: deferred to the job, no failure")

def real_apfs_tests(tmp):
    print("12. --real-apfs: a fresh APFS image, the real diskutil and plutil; only sysctl, logger and sleep are stand-ins")
    rig = Rig(tmp / "real")
    stubs = tmp / "real-bin"
    stubs.mkdir()
    for name in ("sysctl", "logger", "sleep"):
        shutil.copy(rig.bin / name, stubs / name)
    rig.reset(memsize=1 << 30)
    image = tmp / "pool.dmg"
    subprocess.run(["hdiutil", "create", "-quiet", "-size", "1g", "-fs", "APFS", "-volname", "Data", "-layout", "NONE", str(image)],
                   check=True, capture_output=True)
    data = rig.root / "System/Volumes/Data"
    attached = subprocess.run(["hdiutil", "attach", "-nobrowse", "-mountpoint", str(data), str(image)], check=True,
                              capture_output=True, text=True).stdout
    disk = plistlib.loads(subprocess.run(["diskutil", "info", "-plist", str(data)], check=True, capture_output=True).stdout)["APFSContainerReference"]
    check(re.search(r"^/dev/" + disk + r"\b", attached, re.M) is not None, f"the image attached: its Data volume on {data}, the pool {disk}")

    def volumes():
        listing = plistlib.loads(subprocess.run(["diskutil", "apfs", "list", "-plist", disk], check=True, capture_output=True).stdout)
        return [v for v in listing["Containers"][0]["Volumes"] if v["Name"] == "VM"]

    def install():
        env = rig.env(PIANO_SWAPVM_DATA=str(data))
        env["PIANO_SWAPVM_PATH"] = f"{stubs}:{os.environ['PATH']}"
        result = subprocess.run(["/bin/sh", str(SCRIPT), "--install"], env=env, capture_output=True, text=True, timeout=120)
        return result.returncode, result.stdout + result.stderr

    try:
        rc, out = install()
        vms = volumes()
        check(rc == 0 and "; added)" in line(out) and len(vms) == 1 and vms[0]["Roles"] == ["VM"],
              f"the real addVolume: one VM volume with the VM role ({line(out)})")
        check(bool(vms) and not vms[0]["CapacityQuota"], f"no quota on the real volume: {bool(vms) and vms[0]['CapacityQuota']}")
        first = vms[0]["DeviceIdentifier"] if vms else ""
        rc, out = install()
        vms = volumes()
        check(rc == 0 and "; recorded)" in line(out) and len(vms) == 1 and vms[0]["DeviceIdentifier"] == first,
              f"a second --install on the real image adds nothing ({line(out)})")
        check((rig.state / "volume").read_text().split() == [first, vms[0]["APFSVolumeUUID"]], "the record holds the real device and UUID")
    finally:
        for volume in volumes():
            subprocess.run(["diskutil", "apfs", "deleteVolume", volume["DeviceIdentifier"]], capture_output=True)
        subprocess.run(["hdiutil", "detach", f"/dev/{disk}"], capture_output=True)


def main():
    with tempfile.TemporaryDirectory(prefix="userland-swap-") as folder:
        tmp = Path(folder).resolve()
        install_tests(tmp)
        stale_tests(tmp)
        installer_tests(tmp)
        if REAL:
            real_apfs_tests(tmp)
    print(f"\n{'PASS' if not failures else 'FAIL'}: {len(failures)} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())

# __TESTS4__
