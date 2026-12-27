#!/usr/bin/env python3
"""Host unit tests for piano-boot-quiet.sh (strictly offline, stub launchctl/pmset)."""
import os
import re
import shutil
import subprocess
import tempfile
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

HERE = Path(__file__).resolve().parent
SCRIPT = HERE / "piano-boot-quiet.sh"

# Restore batch R1 (2026-12-09, the boot-quiet phase 2 REA): eight one-shot calendar jobs that left
# the policy lists. No list may plan them again, and the script enables each again exactly once.
R1_SYSTEM = ("com.apple.usbctelemetryd", "com.apple.csrutil.report", "com.apple.logkextloadsd",
             "com.apple.systemstats.daily")
R1_GUI = ("com.apple.pluginkit.pkreporter", "com.apple.appleseed.seedusaged",
          "com.apple.loginwindow.LWWeeklyMessageTracer", "com.apple.speech.speechdatainstallerd")
R1 = set(R1_SYSTEM + R1_GUI)
# Restore batch R2 (2026-12-18): com.apple.duetexpertd hosts com.apple.proactive.appDirectory
# (ATXAppDirectoryClient), without which Siri AI's Apps (Launchpad) grid (SpotlightUIShared.AppZKWQuery)
# gets NSCocoaErrorDomain 4099 and renders 0 categories / 0 icons. Re-enabled once and bootstrapped
# into a live gui/<uid> session if not loaded.
# nfcd and accessoryupdaterd (2026-12-27): no respawn loop, and a stock Mac without the hardware runs both.
R2_SYSTEM = ("com.apple.nfcd", "com.apple.accessoryupdaterd")
R2_GUI = ("com.apple.duetexpertd",)
R2 = set(R2_SYSTEM + R2_GUI)
POLICY_LISTS = ("SYS_BROKEN", "SYS_TELEMETRY", "SYS_FORCE_ENABLED_BOOTOUT", "GUI_BROKEN", "GUI_TELEMETRY")
# The former GUI_BLOAT (2026-12-27): on-demand agents this policy had off as "bloat". An installed system gets the state its
# receipt recorded; one recorded as `true` was off before the policy and is left alone.
RESTORED_GUI = (
    "com.apple.amsengagementd", "com.apple.tipsd", "com.apple.newsd", "com.apple.gamed", "com.apple.peopled",
    "com.apple.assistantd", "com.apple.siriinferenced", "com.apple.siriknowledged", "com.apple.siriappintentsd",
    "com.apple.suggestd", "com.apple.SiriTTSTrainingAgent", "com.apple.intelligencecontextd",
    "com.apple.intelligenceflowd", "com.apple.intelligenceplatformd", "com.apple.intelligencetasksd",
    "com.apple.visualintelligenced", "com.apple.callintelligenced", "com.apple.knowledgeconstructiond",
    "com.apple.spotlightknowledged", "com.apple.spotlightknowledged.importer", "com.apple.spotlightknowledged.updater")
# Still held of the 28 names of the 2026-12-26 trial: Live Text until W-223 is right on a tablet, the rest for the owner.
STILL_HELD = {"system": ("com.apple.SubmitDiagInfo", "com.apple.powerdatad"),
              "gui/501": ("com.apple.mediaanalysisd", "com.apple.ap.adprivacyd", "com.apple.parsec-fbf")}


def script_list(*names):
    """The labels of the script's own lists of these names."""
    text = SCRIPT.read_text()
    return [label for name in names for label in re.search(rf"^{name}='(.*?)'", text, re.M | re.S).group(1).split()]


# How many labels a run switches off, from the lists themselves: the system ones and UID 501's, the same in both profiles.
# The rows that need a user agent on the off side name the opt-in com.apple.homed (HOME).
SYS_OFF = len(script_list("SYS_BROKEN", "SYS_TELEMETRY"))
GUI_MIN = len(script_list("GUI_BROKEN", "GUI_TELEMETRY"))
HOME = "com.apple.homed"

MUST_KEEP = {
    "com.apple.airportd",
    "com.apple.bluetoothd",
    "com.apple.coreaudiod",
    "com.apple.audiomxd",
    "com.apple.WindowServer",
    "com.apple.loginwindow",
    "com.apple.dasd",
    "com.apple.metadata.mds",
    "com.apple.metadata.mds.index",
    "com.apple.metadata.mds.scan",
    "com.apple.photolibraryd",
    "com.apple.cloudphotod",
    "com.apple.photoanalysisd",
    # com.apple.mediaanalysisd left this set on 2026-12-01 (GUI_BROKEN in the script); it comes back with W-223.
    "com.apple.mobileassetd",
    "com.apple.cloudd",
    "com.apple.syncdefaultsd",
    "com.apple.identityservicesd",
    "com.apple.bird",
    "com.apple.analyticsd",
    "com.apple.chronod",
    # Gates 5/6 of the 2026-12-02 Apple-ecosystem REA: the safe desktop-UX daemons are never
    # quiet-policy material; piano-desktop-ux enables and loads them (docs/userland.md section 6d).
    "com.apple.GamePolicyAgent",
    "com.apple.GameController.gamecontrollerd",
    "com.apple.WindowManager.agent",   # the live label; its plist file is com.apple.WindowManager.plist
    "com.apple.usernoted",
    # Serves com.apple.siri.VoiceShortcuts.xpc; without it the Control Center Stage Manager control
    # (WindowManagerControlsExtension) crashes at every login (2026-12-01, WidgetKit ControlAction.swift:70).
    "com.apple.siriactionsd",
    "com.apple.weatherd",
    "com.apple.homed",
    "com.apple.tmp_cleaner",
    "com.apple.newsyslog",
    "com.apple.smb.preferences",
    # Restore batch R1 (2026-12-09): the eight one-shot calendar jobs left the lists; a later edit
    # must not plan them again.
    *R1,
    # Restore batch R2 (2026-12-18): com.apple.duetexpertd serves com.apple.proactive.appDirectory
    # for the Apps (Launchpad) grid and must never be disabled by boot-quiet again.
    *R2,
    *RESTORED_GUI,
}

# The --apply pass makes ~170 launchctl stub calls. A "#!/usr/bin/env python3"
# stub pays a full interpreter startup each time (300 ms+ on a loaded hosted CI
# runner, ~50 s of wall clock for one --apply) and that scheduling-dependent
# startup is what made the subprocess timeout=45 fire in CI run 47818414934.
# A /bin/sh stub starts in a few milliseconds and does not scale with runner
# load, so the fake environment carries no wall-clock dependency.
# Line-oriented stub DB ($STUB_DB): domain <d> | override <od> <label> <state> |
# loaded <dom> <label> | powernap <n> | fail <op> | call <args...> | pmset <args...>
LAUNCHCTL_STUB = r'''#!/bin/sh
db=$STUB_DB
cmd=$1
target=$2
printf 'call %s\n' "$*" >>"$db"
first=${target%%/*}
rest=${target#*/}
case $first in
  system) dom=system; lbl=$rest ;;
  gui|user)
    seg=${rest%%/*}
    dom=$first/$seg
    case $rest in */*) lbl=${rest#*/} ;; *) lbl='' ;; esac ;;
  *) dom=$target; lbl='' ;;
esac
od=$dom
# gui/<uid> and user/<uid> share the per-UID override table on macOS.
case $dom in gui/*|user/*) od=uid/${dom#*/} ;; esac

case $cmd in
print)
  grep -qxF "domain $dom" "$db" || exit 113
  if [ -z "$lbl" ]; then printf '%s = {}\n' "$dom"; exit 0; fi
  if grep -qxF "idle $dom $lbl" "$db"; then printf '%s/%s = { state = not running, last exit code = 0 }\n' "$dom" "$lbl"; exit 0; fi
  if grep -qxF "loaded $dom $lbl" "$db"; then printf '%s/%s = { state = running }\n' "$dom" "$lbl"; exit 0; fi
  exit 113
  ;;
print-disabled)
  grep -qxF "domain $dom" "$db" || exit 113
  printf 'disabled services = {\n'
  awk -v od="$od" '$1 == "override" && $2 == od { printf "\t\"%s\" => %s\n", $3, $4 }' "$db"
  printf '}\n'
  exit 0
  ;;
disable)
  grep -qxF "fail disable:$dom/$lbl" "$db" && exit 1
  grep -qxF "domain $dom" "$db" || exit 125
  awk -v od="$od" -v l="$lbl" '$1 == "override" && $2 == od && $3 == l { next } { print } END { print "override", od, l, "disabled" }' "$db" > "$db.new" && mv -f "$db.new" "$db"
  exit 0
  ;;
enable)
  grep -qxF "fail enable:$dom/$lbl" "$db" && exit 1
  grep -qxF "domain $dom" "$db" || exit 125
  awk -v od="$od" -v l="$lbl" '$1 == "override" && $2 == od && $3 == l { next } { print } END { print "override", od, l, "enabled" }' "$db" > "$db.new" && mv -f "$db.new" "$db"
  exit 0
  ;;
bootout)
  grep -qxF "fail bootout:$dom/$lbl" "$db" && exit 1
  if grep -qxF "loaded $dom $lbl" "$db"; then
    awk -v d="$dom" -v l="$lbl" '$1 == "loaded" && $2 == d && $3 == l { next } { print }' "$db" > "$db.new" && mv -f "$db.new" "$db"
    exit 0
  fi
  exit 3
  ;;
bootstrap)
  plist=$3
  lbl=${plist##*/}
  lbl=${lbl%.plist}
  grep -qxF "fail bootstrap:$dom/$lbl" "$db" && exit 1
  { grep -qxF "domain $dom" "$db" && [ -f "$plist" ]; } || exit 5
  grep -qxF "loaded $dom $lbl" "$db" || printf 'loaded %s %s\n' "$dom" "$lbl" >>"$db"
  exit 0
  ;;
kickstart)
  # launchctl kickstart -k <dom>/<label>: restarts a loaded job; an unknown one is an error.
  target=$3
  dom=${target%/*}
  lbl=${target##*/}
  grep -qxF "fail kickstart:$dom/$lbl" "$db" && exit 1
  grep -qxF "loaded $dom $lbl" "$db" || exit 113
  exit 0
  ;;
*)
  exit 2
  ;;
esac
'''

PMSET_STUB = r'''#!/bin/sh
db=$STUB_DB
printf 'pmset %s\n' "$*" >>"$db"
case "$*" in
-g\ custom)
  printf 'Battery Power:\n powernap             0\nAC Power:\n'
  awk '$1 == "powernap" { printf " powernap             %s\n", $2 }' "$db"
  exit 0
  ;;
-c\ powernap\ ?*)
  grep -qxF "fail pmset:fail" "$db" && exit 1
  awk -v v="$3" '$1 == "powernap" { print "powernap", v; next } { print }' "$db" > "$db.new" && mv -f "$db.new" "$db"
  exit 0
  ;;
esac
exit 2
'''

NOTIFYUTIL_STUB = r'''#!/bin/sh
session=com.unixnu.piano.slim.session
sync=com.unixnu.piano.boot-quiet.sync
[ "$#" -eq 6 ] && [ "$1" = -w ] && [ "$2" = "$session" ] && [ "$3" = -w ] && [ "$4" = "$sync" ] \
  && [ "$5" = -p ] && [ "$6" = "$sync" ] || exit 1
grep -qxF "domain gui/501" "$STUB_DB" || printf 'domain gui/501\n' >>"$STUB_DB"
printf '%s\n' "$BOOT_QUIET_EVENT"
'''


class Harness:
    def __init__(self, tmp: Path):
        self.root = tmp / "root"
        self.bin = tmp / "bin"
        self.bin.mkdir()
        (self.root / "System/Library/LaunchDaemons").mkdir(parents=True)
        (self.root / "System/Library/LaunchAgents").mkdir(parents=True)
        self.db_path = tmp / "db.json"
        for name, body in (("launchctl", LAUNCHCTL_STUB), ("pmset", PMSET_STUB), ("notifyutil", NOTIFYUTIL_STUB),
                           ("logger", "#!/bin/sh\nexit 0\n")):
            p = self.bin / name
            p.write_text(body)
            p.chmod(0o755)
        # No-op logger so host log stays clean.
        lg = self.bin / "logger"
        lg.write_text("#!/bin/sh\nexit 0\n")
        lg.chmod(0o755)
        self.reset_db()

    def reset_db(self, *, gui=True, user=True, disabled=None, loaded=None, ac_powernap=1, fail_ops=None):
        domains = ["system"]
        if gui:
            domains.append("gui/501")
        if user:
            domains.append("user/501")
        self.save({
            "domains": domains,
            "disabled": disabled or {
                "system": {"com.apple.mobileactivationd": "disabled", "com.apple.lskdd": "disabled"},
                "uid/501": {"com.apple.duetexpertd": "enabled"},
            },
            "loaded": loaded or {
                "system": [
                    "com.apple.mobileactivationd",
                    "com.apple.prngseedd",
                    "com.apple.fairplayd",
                ],
                "gui/501": [
                    "com.apple.duetexpertd",
                    "com.apple.weatherd",
                    HOME,
                ],
            },
            "ac_powernap": ac_powernap,
            "fail_ops": fail_ops or [],
            "calls": [],
            "pmset_calls": [],
        })
        # Create dummy plists for all loaded/common targets so bootstrap tests work.
        for l in (*script_list("SYS_BROKEN", "SYS_TELEMETRY"), *R1_SYSTEM, *R2_SYSTEM):
            (self.root / "System/Library/LaunchDaemons" / f"{l}.plist").write_text("<plist/>")
        for l in (*script_list("GUI_BROKEN", "GUI_TELEMETRY"), *RESTORED_GUI, *R1_GUI, *R2_GUI, HOME,
                  "com.apple.weatherd", "com.apple.chronod", "com.apple.siriactionsd"):
            (self.root / "System/Library/LaunchAgents" / f"{l}.plist").write_text("<plist/>")

    def save(self, db):
        lines = [f"domain {d}" for d in db["domains"]]
        for od, table in db["disabled"].items():
            for label, state in table.items():
                lines.append(f"override {od} {label} {state}")
        for dom, labels in db["loaded"].items():
            for label in labels:
                lines.append(f"loaded {dom} {label}")
        lines.append(f"powernap {db['ac_powernap']}")
        for op in db["fail_ops"]:
            lines.append(f"fail {op}")
        for args in db["calls"]:
            lines.append("call " + " ".join(args))
        for args in db["pmset_calls"]:
            lines.append("pmset " + " ".join(args))
        self.db_path.write_text("\n".join(lines) + "\n")

    def db(self):
        data = {"domains": [], "disabled": {}, "loaded": {}, "ac_powernap": None,
                "fail_ops": [], "calls": [], "pmset_calls": []}
        for line in self.db_path.read_text().splitlines():
            kind, *rest = line.split(" ")
            if kind == "domain":
                data["domains"].append(rest[0])
            elif kind == "override":
                data["disabled"].setdefault(rest[0], {})[rest[1]] = rest[2]
            elif kind == "loaded":
                data["loaded"].setdefault(rest[0], []).append(rest[1])
            elif kind == "powernap":
                data["ac_powernap"] = int(rest[0])
            elif kind == "fail":
                data["fail_ops"].append(rest[0])
            elif kind == "call":
                data["calls"].append(rest)
            elif kind == "pmset":
                data["pmset_calls"].append(rest)
        # The python stub kept empty per-domain lists via setdefault; a line-oriented
        # DB only has keys that were written, so seed the same shape here.
        for dom in data["domains"]:
            data["loaded"].setdefault(dom, [])
        return data

    def run(self, *args, shell="/bin/sh", event="com.unixnu.piano.slim.session", script=SCRIPT):
        env = dict(os.environ)
        env["PATH"] = f"{self.bin}:/usr/bin:/bin"
        env["PIANO_USERLAND_ROOT"] = str(self.root)
        env["PIANO_BOOT_QUIET_NO_ROOT"] = "1"
        env["STUB_DB"] = str(self.db_path)
        env["BOOT_QUIET_EVENT"] = event
        return subprocess.run([shell, str(script), *args], env=env, capture_output=True, text=True, timeout=45)


def run_tests():
    # 0. Syntax check under /bin/sh (and dash if available).
    for sh in ("/bin/sh", shutil.which("dash")):
        if not sh:
            continue
        r = subprocess.run([sh, "-n", str(SCRIPT)], capture_output=True, text=True)
        assert r.returncode == 0, f"{sh} -n failed: {r.stderr}"

    with tempfile.TemporaryDirectory(prefix="test-boot-quiet-") as td:
        tmp = Path(td)
        h = Harness(tmp)

        # 1. Dry-run makes zero changes and touches zero must-keep services.
        r = h.run("--dry-run")
        assert r.returncode == 0, r.stdout + r.stderr
        assert "DRY-RUN complete" in r.stdout
        assert not (h.root / "private/var/db/piano-userland/boot-quiet/receipt.tsv").exists()
        for keep in MUST_KEEP:
            assert f" {keep} " not in r.stdout, f"MUST_KEEP leaked into default plan: {keep}"
        assert "com.apple.prngseedd" in r.stdout
        assert "com.apple.lskdd" in r.stdout
        assert "com.apple.duetexpertd" not in r.stdout
        assert "force-enabled" in r.stdout and "com.apple.mobileactivationd" in r.stdout
        # 2026-12-01: the fairplayd respawn loop is planned in the default profile ...
        assert " system     com.apple.fairplayd " in r.stdout, r.stdout
        assert h.db()["ac_powernap"] == 1
        # ... and in the minimal one (broken buckets are not optional), with nothing else of the photo stack.
        r_min = h.run("--profile", "minimal", "--dry-run")
        assert r_min.returncode == 0, r_min.stdout + r_min.stderr
        assert "com.apple.fairplayd" in r_min.stdout
        for keep in ("com.apple.photoanalysisd", "com.apple.photolibraryd", "com.apple.cloudphotod", "com.apple.fairplaydeviceidentityd"):
            assert keep not in r_min.stdout and keep not in r.stdout, keep
        # Restore batch R1 (2026-12-09): no list plans the eight one-shot calendar jobs, and a dry-run
        # writes nothing (not their one-time receipt either).
        for label in R1:
            assert label not in r.stdout and label not in r_min.stdout, label
        assert "R1     one-time enable: 8 of 8" in r.stdout and not (h.root / "private/var/db/piano-userland/boot-quiet").exists()

        # 2. Apply (recommended): disables + boots out all targets, sets powernap=0, handles mobileactivationd bootout.
        r = h.run("--include-home", "--apply")
        assert r.returncode == 0, r.stdout + r.stderr
        assert f"PASS applied={SYS_OFF + GUI_MIN + 1} " in r.stdout, r.stdout
        assert "com.apple.mobileactivationd=booted_out" in r.stdout
        db = h.db()
        assert db["ac_powernap"] == 0
        assert db["disabled"]["system"]["com.apple.prngseedd"] == "disabled"
        assert db["disabled"]["system"]["com.apple.lskdd"] == "disabled"
        assert db["disabled"]["uid/501"]["com.apple.duetexpertd"] == "enabled"
        for call in db["calls"]:
            if call[0] in {"disable", "bootout", "enable"}:
                assert call[1].rsplit("/", 1)[-1] not in MUST_KEEP - {HOME}, call
        assert "com.apple.prngseedd" not in db["loaded"]["system"]
        assert "com.apple.duetexpertd" in db["loaded"]["gui/501"]
        assert "com.apple.mobileactivationd" not in db["loaded"]["system"]
        assert db["disabled"]["system"]["com.apple.fairplayd"] == "disabled"
        assert db["disabled"]["uid/501"][HOME] == "disabled"
        assert "com.apple.fairplayd" not in db["loaded"]["system"]
        assert HOME not in db["loaded"]["gui/501"]
        assert ["disable", "system/com.apple.fairplayd"] in db["calls"]
        assert ["bootout", "system/com.apple.fairplayd"] in db["calls"]
        assert ["disable", f"gui/501/{HOME}"] in db["calls"]
        assert ["bootout", f"gui/501/{HOME}"] in db["calls"]
        # Receipt recorded original states accurately (lskdd was true, prngseedd was default; duetexpertd is kept on).
        receipt = (h.root / "private/var/db/piano-userland/boot-quiet/receipt.tsv").read_text()
        assert "system\tcom.apple.prngseedd\tdefault\n" in receipt
        assert "system\tcom.apple.lskdd\ttrue\n" in receipt
        assert "com.apple.duetexpertd" not in receipt
        assert "system\tcom.apple.fairplayd\tdefault\n" in receipt
        assert f"gui/501\t{HOME}\tdefault\n" in receipt
        assert "com.apple.mobileactivationd" not in receipt  # force-enabled never in persistent receipt

        # 3. Repeated --apply is idempotent and preserves original receipt values!
        r2 = h.run("--include-home", "--apply")
        assert r2.returncode == 0, r2.stdout + r2.stderr
        receipt2 = (h.root / "private/var/db/piano-userland/boot-quiet/receipt.tsv").read_text()
        assert receipt2 == receipt, "Repeated --apply clobbered original receipt!"

        # 4. --status passes when compliant, fails on drift.
        rs = h.run("--status")
        assert rs.returncode == 0 and "PASS ok=" in rs.stdout, rs.stdout + rs.stderr
        # Simulate drift: re-enable prngseedd.
        d = h.db()
        d["disabled"]["system"]["com.apple.prngseedd"] = "enabled"
        h.save(d)
        rs_drift = h.run("--status")
        assert rs_drift.returncode != 0 and "DRIFT system/com.apple.prngseedd" in rs_drift.stdout

        # 5. --rollback restores exact prior state (lskdd stays disabled, duetexpertd & prngseedd enabled + bootstrapped, powernap=1).
        rb = h.run("--rollback")
        assert rb.returncode == 0 and "RESTORED count=" in rb.stdout, rb.stdout + rb.stderr
        db = h.db()
        assert db["ac_powernap"] == 1
        assert db["disabled"]["system"]["com.apple.lskdd"] == "disabled"
        assert db["disabled"]["uid/501"]["com.apple.duetexpertd"] == "enabled"
        assert db["disabled"]["system"]["com.apple.prngseedd"] == "enabled"
        assert "com.apple.prngseedd" in db["loaded"]["system"]
        assert "com.apple.duetexpertd" in db["loaded"]["gui/501"]
        # A system and a user label come back exactly as they were (no override before -> enabled, loaded again).
        assert db["disabled"]["system"]["com.apple.fairplayd"] == "enabled"
        assert db["disabled"]["uid/501"][HOME] == "enabled"
        assert "com.apple.fairplayd" in db["loaded"]["system"]
        assert HOME in db["loaded"]["gui/501"]
        assert not (h.root / "private/var/db/piano-userland/boot-quiet/receipt.tsv").exists()

        # 6. Pre-login apply (gui/501 absent) -> PENDING for GUI, system applied; then GUI login completes apply;
        #    rollback without gui/501 succeeds via user/501 fallback!
        h.reset_db(gui=False, user=True)
        r_pre = h.run("--profile", "minimal", "--include-home", "--apply")
        assert r_pre.returncode == 0 and f"PENDING applied={SYS_OFF} gui_pending={GUI_MIN + 1}" in r_pre.stdout, r_pre.stdout + r_pre.stderr
        assert h.db()["disabled"]["system"]["com.apple.fairplayd"] == "disabled"
        assert HOME not in h.db()["disabled"].get("uid/501", {})
        r_status = h.run("--status")
        assert r_status.returncode == 0 and "PENDING" in r_status.stdout, r_status.stdout + r_status.stderr
        # Now GUI logs in:
        d = h.db()
        d["domains"].append("gui/501")
        h.save(d)
        r_post = h.run("--profile", "minimal", "--include-home", "--apply")
        assert r_post.returncode == 0 and f"PASS applied={SYS_OFF + GUI_MIN + 1} " in r_post.stdout, r_post.stdout + r_post.stderr
        assert h.db()["disabled"]["uid/501"][HOME] == "disabled"
        # Now log out (gui/501 absent, user/501 present) and rollback:
        d = h.db()
        d["domains"].remove("gui/501")
        h.save(d)
        r_rb = h.run("--rollback")
        assert r_rb.returncode == 0 and f"RESTORED count={SYS_OFF + GUI_MIN + 1}" in r_rb.stdout, r_rb.stdout + r_rb.stderr
        assert h.db()["disabled"]["uid/501"][HOME] == "enabled"
        assert h.db()["disabled"]["system"]["com.apple.fairplayd"] == "enabled"

        # 7. force-enabled mobileactivationd bootout refusal does NOT fail --apply.
        h.reset_db(fail_ops=["bootout:system/com.apple.mobileactivationd"])
        r_fe = h.run("--profile", "minimal", "--apply")
        assert r_fe.returncode == 0 and "com.apple.mobileactivationd=force_enabled_kept" in r_fe.stdout, r_fe.stdout + r_fe.stderr

        # 8. Failure during rollback retains unrestored entry in receipt (no silent drop).
        d = h.db()
        d["fail_ops"] = ["enable:system/com.apple.prngseedd"]
        h.save(d)
        r_fail = h.run("--rollback")
        assert r_fail.returncode != 0
        rem = (h.root / "private/var/db/piano-userland/boot-quiet/receipt.tsv").read_text()
        assert rem.strip() == "system\tcom.apple.prngseedd\tdefault"
        # Retry after transient failure clears:
        d = h.db()
        d["fail_ops"] = []
        h.save(d)
        r_retry = h.run("--rollback")
        assert r_retry.returncode == 0 and "RESTORED count=1" in r_retry.stdout

        # 9. Home is opt-in; the old widget switch can no longer disable chronod.
        h.reset_db()
        r_opt = h.run("--profile", "minimal", "--include-home", "--dry-run")
        assert r_opt.returncode == 0
        assert "com.apple.chronod" not in r_opt.stdout and "com.apple.homed" in r_opt.stdout
        assert h.run("--include-widgets", "--apply").returncode == 2

        # 10. The daemon finishes after login, including a login racing registration.
        for event in ("com.unixnu.piano.slim.session", "com.unixnu.piano.boot-quiet.sync"):
            h.reset_db(gui=False)
            r_boot = h.run("--profile", "minimal", "--include-home", "--boot", event=event)
            assert r_boot.returncode == 0 and f"PENDING applied={SYS_OFF} " in r_boot.stdout and f"PASS applied={GUI_MIN + 1} " in r_boot.stdout, r_boot.stdout + r_boot.stderr
            assert h.db()["pmset_calls"] == [["-g", "custom"], ["-c", "powernap", "0"]]
            assert h.db()["disabled"]["uid/501"][HOME] == "disabled"
            assert h.run("--rollback").returncode == 0

        # 11. An unwritable Power Nap receipt must prevent any change to the setting.
        h.reset_db()
        (h.root / "private/var/db/piano-userland/boot-quiet/powernap.orig.new").mkdir()
        r_receipt = h.run("--profile", "minimal", "--apply")
        assert r_receipt.returncode == 1 and "could not save AC Power Nap receipt" in r_receipt.stdout
        assert h.db()["ac_powernap"] == 1

        # 12. A reboot while the installer is retiring the unit leaves policy alone.
        h.reset_db(gui=False)
        (h.root / "private/var/db/piano-userland/boot-quiet/retiring").touch()
        r_retiring = h.run("--boot")
        assert r_retiring.returncode == 0 and "paused for installer rollback" in r_retiring.stdout
        assert not h.db()["calls"] and not h.db()["pmset_calls"]

        # 13. A label taken out of the lists (com.apple.siriactionsd, 2026-12-01) is retired on an installed system:
        #     its recorded original comes back, it leaves the receipt, the listed entries stay; dry-run and status show it
        #     first; with no user domain it waits for the login pass; rollback afterwards never touches it.
        state = h.root / "private/var/db/piano-userland/boot-quiet"
        stale = "gui/501\tcom.apple.siriactionsd\tfalse\n"
        kept = "system\tcom.apple.prngseedd\tdefault\n"

        def installed_with_stale(**kw):
            shutil.rmtree(state, ignore_errors=True)
            state.mkdir(parents=True)
            (state / "receipt.tsv").write_text(kept + stale)
            h.reset_db(disabled={"system": {"com.apple.prngseedd": "disabled"},
                                 "uid/501": {"com.apple.siriactionsd": "disabled"}},
                       loaded={"system": ["com.apple.fairplayd"], "gui/501": ["com.apple.weatherd"]}, **kw)

        installed_with_stale()
        r_dry = h.run("--dry-run")
        assert r_dry.returncode == 0 and "RETIRE gui/501" in r_dry.stdout and "com.apple.siriactionsd" in r_dry.stdout, r_dry.stdout
        assert " PLAN  gui/501    com.apple.siriactionsd " not in r_dry.stdout
        r_st = h.run("--status")
        assert r_st.returncode == 0 and "RETIRE pending gui/501/com.apple.siriactionsd" in r_st.stdout, r_st.stdout + r_st.stderr
        assert h.db()["disabled"]["uid/501"]["com.apple.siriactionsd"] == "disabled"  # dry-run/status change nothing
        r_ret = h.run("--apply")
        assert r_ret.returncode == 0 and "retired gui/501/com.apple.siriactionsd" in r_ret.stdout and "retired=1" in r_ret.stdout, r_ret.stdout
        db = h.db()
        assert db["disabled"]["uid/501"]["com.apple.siriactionsd"] == "enabled"
        assert "com.apple.siriactionsd" in db["loaded"]["gui/501"]  # bootstrapped back into the live GUI domain
        receipt = (state / "receipt.tsv").read_text()
        assert "siriactionsd" not in receipt and kept in receipt, receipt
        assert ["disable", "gui/501/com.apple.siriactionsd"] not in db["calls"]
        rs13 = h.run("--status")
        assert rs13.returncode == 0 and "PASS ok=" in rs13.stdout and "RETIRE" not in rs13.stdout, rs13.stdout
        r_rb13 = h.run("--rollback")
        assert r_rb13.returncode == 0
        assert not [c for c in h.db()["calls"][len(db["calls"]):] if "siriactionsd" in " ".join(c)]

        # No user domain yet (boot before login): the retire waits, the rest applies, then the login pass retires it.
        installed_with_stale(gui=False, user=False)
        r_wait = h.run("--profile", "minimal", "--apply")
        assert r_wait.returncode == 0 and "PENDING" in r_wait.stdout and "retired" not in r_wait.stdout, r_wait.stdout
        assert stale in (state / "receipt.tsv").read_text()
        assert h.db()["disabled"]["uid/501"]["com.apple.siriactionsd"] == "disabled"
        d = h.db()
        d["domains"] += ["gui/501", "user/501"]
        h.save(d)
        r_login = h.run("--profile", "minimal", "--apply")
        assert r_login.returncode == 0 and "retired gui/501/com.apple.siriactionsd" in r_login.stdout, r_login.stdout
        assert f"PASS applied={SYS_OFF + GUI_MIN} " in r_login.stdout, r_login.stdout
        assert h.db()["disabled"]["uid/501"]["com.apple.siriactionsd"] == "enabled"
        assert "siriactionsd" not in (state / "receipt.tsv").read_text()

        # The boot path: the system pass leaves the retire pending, the Aqua notification pass completes it.
        installed_with_stale(gui=False)
        r_bt = h.run("--profile", "minimal", "--boot")
        assert r_bt.returncode == 0 and "retired gui/501/com.apple.siriactionsd" in r_bt.stdout, r_bt.stdout + r_bt.stderr
        assert h.db()["disabled"]["uid/501"]["com.apple.siriactionsd"] == "enabled"
        assert h.run("--rollback").returncode == 0

    print("PARTS 1 TO 13 PASSED (piano-boot-quiet.sh)")


def one_time_tests():
    with tempfile.TemporaryDirectory(prefix="test-boot-quiet-once-") as td:
        h = Harness(Path(td))

        # 14. Restore batch R1 (2026-12-09): the eight one-shot calendar jobs are in no policy list, and the script
        #     enables each of them again exactly once (launchctl enable, its own receipt, no bootstrap) and nothing else.
        state = h.root / "private/var/db/piano-userland/boot-quiet"
        r1_file = state / "r1-restore.tsv"

        def r1_lines():
            return sorted(line.split("\t") for line in r1_file.read_text().splitlines())

        def r1_calls(calls):
            """The launchctl writes among calls that name an R1 label: (operation, domain, label)."""
            out = []
            for call in calls:
                if call[0] == "bootstrap":
                    operation, domain, label = call[0], call[1], call[2].rsplit("/", 1)[-1].removesuffix(".plist")
                elif call[0] in ("enable", "disable", "bootout"):
                    operation, domain, label = call[0], call[1].rsplit("/", 1)[0], call[1].rsplit("/", 1)[-1]
                else:
                    continue
                if label in R1:
                    out.append((operation, domain, label))
            return out

        def fresh(**db):
            """An installed state folder with nothing in it, and the stub database as given."""
            shutil.rmtree(state, ignore_errors=True)
            state.mkdir(parents=True)
            h.reset_db(**db)
            return len(h.db()["calls"])

        def keep_off_three(db):
            """prngseedd, fairplayd and the mobileactivationd bootout are handled as before."""
            assert db["disabled"]["system"]["com.apple.prngseedd"] == "disabled"
            assert db["disabled"]["system"]["com.apple.fairplayd"] == "disabled"
            assert "com.apple.prngseedd" not in db["loaded"]["system"] and "com.apple.fairplayd" not in db["loaded"]["system"]
            assert "com.apple.mobileactivationd" not in db["loaded"]["system"]

        # a. No policy list names them (the text of the six lists, and the plan of both profiles with --include-home).
        text = SCRIPT.read_text()
        for name in POLICY_LISTS:
            block = re.search(rf"^{name}='(.*?)'", text, re.M | re.S)
            assert block, name
            assert not R1 & set(block.group(1).split()), f"{name} still names an R1 label"
        assert R1 <= MUST_KEEP
        h.reset_db()
        for args in (("--dry-run",), ("--profile", "minimal", "--dry-run"), ("--include-home", "--dry-run")):
            r_none = h.run(*args)
            assert r_none.returncode == 0 and all(f" {label} " not in r_none.stdout for label in R1), r_none.stdout

        # b. A fresh system: nothing was disabled, so nothing is written; the receipt records that, once.
        start = fresh()
        r = h.run("--apply")
        assert r.returncode == 0 and "r1=" not in r.stdout, r.stdout + r.stderr
        assert r1_lines() == sorted([["system", label, "default"] for label in R1_SYSTEM] +
                                    [["gui/501", label, "default"] for label in R1_GUI]), r1_lines()
        assert r1_calls(h.db()["calls"][start:]) == []
        assert "R1     one-time enable: 0 of 8" in h.run("--dry-run").stdout

        # c. An installed system whose receipt is gone: the eight are disabled and nothing names them. Exactly those
        #    eight are enabled, each once, in the domain they were disabled in; no bootstrap, no other label.
        disabled = {"system": {label: "disabled" for label in R1_SYSTEM}, "uid/501": {label: "disabled" for label in R1_GUI}}
        start = fresh(disabled=disabled, loaded={"system": ["com.apple.mobileactivationd", "com.apple.prngseedd"],
                                                 "gui/501": ["com.apple.weatherd"]})
        r_dry = h.run("--dry-run")
        assert r_dry.returncode == 0 and "R1     one-time enable: 8 of 8" in r_dry.stdout and not r1_file.exists(), r_dry.stdout
        start = len(h.db()["calls"])
        r = h.run("--apply")
        assert r.returncode == 0 and f"PASS applied={SYS_OFF + GUI_MIN} " in r.stdout and " r1=8" in r.stdout, r.stdout + r.stderr
        calls = h.db()["calls"][start:]
        want = [("enable", "system", label) for label in R1_SYSTEM] + [("enable", "gui/501", label) for label in R1_GUI]
        assert sorted(r1_calls(calls)) == sorted(want), r1_calls(calls)
        assert not [c for c in calls if c[0] == "enable" and c[1].rsplit("/", 1)[-1] not in R1], calls
        assert not [c for c in calls if c[0] == "bootstrap" and c[2].rsplit("/", 1)[-1].removesuffix(".plist") in R1], calls
        db = h.db()
        assert all(db["disabled"][table][label] == "enabled" for table, labels in (("system", R1_SYSTEM), ("uid/501", R1_GUI))
                   for label in labels)
        keep_off_three(db)
        assert r1_lines() == sorted([["system", label, "true"] for label in R1_SYSTEM] +
                                    [["gui/501", label, "true"] for label in R1_GUI]), r1_lines()
        settled = r1_lines()
        # ... once: a second apply never touches them again; disabled again by the owner's own hand, a boot must not
        # give one back a second time; rollback keeps them on and a third apply stays quiet.
        start = len(h.db()["calls"])
        r_again = h.run("--apply")
        assert r_again.returncode == 0 and " r1=" not in r_again.stdout, r_again.stdout
        r_st = h.run("--status")
        assert r_st.returncode == 0 and f"PASS ok={SYS_OFF + GUI_MIN} " in r_st.stdout and "R1" not in r_st.stdout, r_st.stdout
        d = h.db()
        d["disabled"]["system"]["com.apple.csrutil.report"] = "disabled"
        h.save(d)
        r_owner = h.run("--apply")
        assert r_owner.returncode == 0 and " r1=" not in r_owner.stdout, r_owner.stdout
        assert h.db()["disabled"]["system"]["com.apple.csrutil.report"] == "disabled"
        assert h.run("--rollback").returncode == 0
        assert h.run("--apply").returncode == 0
        assert r1_calls(h.db()["calls"][start:]) == []
        db = h.db()
        assert all(db["disabled"][table][label] == "enabled" for table, labels in (("system", R1_SYSTEM), ("uid/501", R1_GUI))
                   for label in labels if label != "com.apple.csrutil.report")
        assert db["disabled"]["system"]["com.apple.csrutil.report"] == "disabled"
        assert r1_lines() == settled and "r1-restore" in "".join(p.name for p in state.iterdir())

        # d. An installed system whose receipt names them: the step takes the entries over (enable only, no bootstrap
        #    by retire_stale), they leave the receipt, and one the receipt records as disabled before the unit (original
        #    true: our seed's, the receipt cannot say whose) is enabled too.
        disabled = {"system": {"com.apple.usbctelemetryd": "disabled", "com.apple.csrutil.report": "disabled",
                               "com.apple.logkextloadsd": "disabled", "com.apple.prngseedd": "disabled"},
                    "uid/501": {"com.apple.pluginkit.pkreporter": "disabled", "com.apple.appleseed.seedusaged": "disabled",
                                "com.apple.speech.speechdatainstallerd": "enabled"}}
        start = fresh(disabled=disabled)
        (state / "receipt.tsv").write_text(
            "system\tcom.apple.usbctelemetryd\tdefault\nsystem\tcom.apple.csrutil.report\ttrue\n"
            "system\tcom.apple.logkextloadsd\tfalse\nsystem\tcom.apple.systemstats.daily\tdefault\n"
            "gui/501\tcom.apple.pluginkit.pkreporter\tdefault\ngui/501\tcom.apple.appleseed.seedusaged\tfalse\n"
            "system\tcom.apple.prngseedd\tdefault\n")
        start = len(h.db()["calls"])
        r = h.run("--apply")
        assert r.returncode == 0 and " r1=5" in r.stdout, r.stdout + r.stderr
        assert sorted(r1_calls(h.db()["calls"][start:])) == sorted([
            ("enable", "system", "com.apple.usbctelemetryd"), ("enable", "system", "com.apple.logkextloadsd"),
            ("enable", "system", "com.apple.csrutil.report"),
            ("enable", "gui/501", "com.apple.pluginkit.pkreporter"), ("enable", "gui/501", "com.apple.appleseed.seedusaged")]), r1_calls(h.db()["calls"][start:])
        db = h.db()
        assert "retired system/com.apple.csrutil.report" not in r.stdout
        assert db["disabled"]["system"]["com.apple.csrutil.report"] == "enabled"   # the seed's disable, not the owner's
        assert db["disabled"]["system"]["com.apple.usbctelemetryd"] == "enabled"
        assert db["disabled"]["system"]["com.apple.logkextloadsd"] == "enabled"
        assert db["disabled"]["uid/501"]["com.apple.appleseed.seedusaged"] == "enabled"
        assert "com.apple.systemstats.daily" not in (state / "receipt.tsv").read_text()   # never disabled: nothing to give back
        receipt = (state / "receipt.tsv").read_text()
        assert not [label for label in R1 if label in receipt] and "com.apple.prngseedd\tdefault" in receipt, receipt
        assert r1_lines() == sorted([
            ["system", "com.apple.usbctelemetryd", "true"], ["system", "com.apple.csrutil.report", "true"],
            ["system", "com.apple.logkextloadsd", "true"], ["system", "com.apple.systemstats.daily", "default"],
            ["gui/501", "com.apple.pluginkit.pkreporter", "true"], ["gui/501", "com.apple.appleseed.seedusaged", "true"],
            ["gui/501", "com.apple.loginwindow.LWWeeklyMessageTracer", "default"],
            ["gui/501", "com.apple.speech.speechdatainstallerd", "false"]]), r1_lines()
        start = len(h.db()["calls"])
        assert h.run("--apply").returncode == 0 and h.run("--rollback").returncode == 0
        assert r1_calls(h.db()["calls"][start:]) == []
        db = h.db()
        assert db["disabled"]["system"]["com.apple.usbctelemetryd"] == "enabled" and db["disabled"]["system"]["com.apple.csrutil.report"] == "enabled"

        # d2. pad2 (12-09): all four system labels recorded `true` at the unit's first apply (seed-era disabled.plist), the four
        #     of UID 501 `default`: every one is enabled on the first R1 run; none is "kept".
        disabled = {"system": {label: "disabled" for label in R1_SYSTEM}, "uid/501": {label: "disabled" for label in R1_GUI}}
        fresh(disabled=disabled)
        (state / "receipt.tsv").write_text("".join(f"system\t{label}\ttrue\n" for label in R1_SYSTEM) +
                                           "system\tcom.apple.prngseedd\tdefault\n")
        start = len(h.db()["calls"])
        r = h.run("--apply")
        assert r.returncode == 0 and " r1=8" in r.stdout and "kept" not in "".join(l for _, _, l in map(tuple, r1_lines())), r.stdout + r.stderr
        assert sorted(r1_calls(h.db()["calls"][start:])) == sorted(want), r1_calls(h.db()["calls"][start:])
        db = h.db()
        assert all(db["disabled"][table][label] == "enabled" for table, labels in (("system", R1_SYSTEM), ("uid/501", R1_GUI))
                   for label in labels)
        assert r1_lines() == sorted([["system", label, "true"] for label in R1_SYSTEM] +
                                    [["gui/501", label, "true"] for label in R1_GUI]), r1_lines()
        keep_off_three(db)
        # An owner disable made AFTER r1-restore.tsv exists is the owner's: the next boot leaves it alone.
        db["disabled"]["system"]["com.apple.logkextloadsd"] = "disabled"
        h.save(db)
        start = len(h.db()["calls"])
        r = h.run("--apply")
        assert r.returncode == 0 and " r1=" not in r.stdout and r1_calls(h.db()["calls"][start:]) == [], r.stdout
        assert h.db()["disabled"]["system"]["com.apple.logkextloadsd"] == "disabled"
        # An r1-restore.tsv written by the earlier helper ("kept": it read receipt `true` as the owner's) is reopened once.
        db = h.db()
        db["disabled"]["system"]["com.apple.csrutil.report"] = "disabled"
        h.save(db)
        lines = r1_file.read_text().replace("system\tcom.apple.csrutil.report\ttrue", "system\tcom.apple.csrutil.report\tkept")
        assert "kept" in lines
        r1_file.write_text(lines)
        start = len(h.db()["calls"])
        r = h.run("--apply")
        assert r.returncode == 0 and " r1=1" in r.stdout, r.stdout + r.stderr
        assert r1_calls(h.db()["calls"][start:]) == [("enable", "system", "com.apple.csrutil.report")], r1_calls(h.db()["calls"][start:])
        assert ["system", "com.apple.csrutil.report", "true"] in r1_lines() and "kept" not in r1_file.read_text()

        # e. Before the login: the four of UID 501 wait for the login pass (status says so); with only user/501 they are
        #    enabled there (the same per-UID table).
        disabled = {"system": {label: "disabled" for label in R1_SYSTEM}, "uid/501": {label: "disabled" for label in R1_GUI}}
        fresh(gui=False, user=False, disabled=disabled, loaded={"system": ["com.apple.mobileactivationd"], "gui/501": []})
        (state / "receipt.tsv").write_text("".join(f"system\t{label}\tdefault\n" for label in R1_SYSTEM))
        start = len(h.db()["calls"])
        r = h.run("--profile", "minimal", "--boot")
        assert r.returncode == 0 and f"PENDING applied={SYS_OFF} gui_pending={GUI_MIN + len(R1_GUI + R2_GUI)} " in r.stdout and " r1=4" in r.stdout, r.stdout + r.stderr
        assert f"PASS applied={GUI_MIN} " in r.stdout, r.stdout
        assert sorted(r1_calls(h.db()["calls"][start:])) == sorted(want), r1_calls(h.db()["calls"][start:])
        db = h.db()
        assert all(db["disabled"][table][label] == "enabled" for table, labels in (("system", R1_SYSTEM), ("uid/501", R1_GUI))
                   for label in labels)
        assert not [label for label in R1 if label in (state / "receipt.tsv").read_text()]
        start = fresh(gui=False, user=True, disabled=disabled)
        r = h.run("--include-home", "--apply")
        assert r.returncode == 0 and f"PENDING applied={SYS_OFF} gui_pending={GUI_MIN + 1} " in r.stdout and " r1=8" in r.stdout, r.stdout + r.stderr
        assert all(("enable", "user/501", label) in r1_calls(h.db()["calls"][start:]) for label in R1_GUI)
        # nobody logged in at all, the receipt naming the four of UID 501: they wait for the login pass untouched
        # (no enable, no bootstrap), the policy applies, and status says both
        disabled = {"uid/501": {label: "disabled" for label in R1_GUI}}
        fresh(gui=False, user=False, disabled=disabled)
        (state / "receipt.tsv").write_text("".join(f"gui/501\t{label}\tdefault\n" for label in R1_GUI))
        r_wait = h.run("--profile", "minimal", "--apply")
        assert r_wait.returncode == 0 and f"PENDING applied={SYS_OFF} gui_pending={GUI_MIN + len(R1_GUI + R2_GUI)} " in r_wait.stdout, r_wait.stdout
        assert "restored gui/501" not in r_wait.stdout and "r1=" not in r_wait.stdout, r_wait.stdout
        r_st = h.run("--status")
        assert r_st.returncode == 0 and "R1 pending: the one-time enable of 4 label(s)" in r_st.stdout, r_st.stdout
        assert "RETIRE pending gui/501/com.apple.pluginkit.pkreporter" in r_st.stdout, r_st.stdout
        assert h.db()["disabled"]["uid/501"]["com.apple.pluginkit.pkreporter"] == "disabled"

        # f. A failing enable is an error that stays open and is retried; retire_stale never takes the entry over.
        fresh(disabled=disabled, fail_ops=["enable:gui/501/com.apple.pluginkit.pkreporter"])
        (state / "receipt.tsv").write_text("gui/501\tcom.apple.pluginkit.pkreporter\tdefault\n")
        start = len(h.db()["calls"])
        r_fail = h.run("--apply")
        assert r_fail.returncode == 1 and "FAIL gui/501/com.apple.pluginkit.pkreporter: the one-time enable did not take" in r_fail.stdout
        assert "errors=1" in r_fail.stdout, r_fail.stdout
        assert "com.apple.pluginkit.pkreporter" in (state / "receipt.tsv").read_text()   # still the step's to do
        assert ("bootstrap", "gui/501", "com.apple.pluginkit.pkreporter") not in r1_calls(h.db()["calls"][start:])
        assert ["gui/501", "com.apple.pluginkit.pkreporter", ""] in r1_lines()
        r_st = h.run("--status")
        assert r_st.returncode != 0 and "R1 pending: the one-time enable of 1 label(s)" in r_st.stdout, r_st.stdout
        d = h.db()
        d["fail_ops"] = []
        h.save(d)
        r_retry = h.run("--apply")
        assert r_retry.returncode == 0 and " r1=1" in r_retry.stdout, r_retry.stdout
        assert h.db()["disabled"]["uid/501"]["com.apple.pluginkit.pkreporter"] == "enabled"
        assert "com.apple.pluginkit.pkreporter" not in (state / "receipt.tsv").read_text()
        assert ["gui/501", "com.apple.pluginkit.pkreporter", "true"] in r1_lines()

        # 15. Restore batch R2 (2026-12-18): com.apple.duetexpertd left GUI_BLOAT so Siri AI's Apps (Launchpad)
        #     grid can query com.apple.proactive.appDirectory. On an installed tablet where duetexpertd was
        #     disabled (either by prior boot-quiet with receipt false/default OR by the VM-era seed with receipt
        #     true / no receipt), --apply enables it once AND bootstraps it into a live gui/501 session, drops any
        #     stale receipt.tsv row, and never overrides a subsequent owner disable.
        r2_file = state / "r2-restore.tsv"
        for name in POLICY_LISTS:
            block = re.search(rf"^{name}='(.*?)'", SCRIPT.read_text(), re.M | re.S)
            assert block and not (R2 & set(block.group(1).split())), f"{name} still names an R2 label"
        assert (tuple(script_list("R2_SYS")), tuple(script_list("R2_GUI"))) == (R2_SYSTEM, R2_GUI)

        # a. Installed system with seed-era `true` in receipt.tsv and live gui/501 (not loaded):
        #    enabled AND bootstrapped into gui/501 once, removed from receipt.tsv.
        fresh(disabled={"uid/501": {"com.apple.duetexpertd": "disabled"}},
              loaded={"system": ["com.apple.mobileactivationd"], "gui/501": ["com.apple.weatherd"]})
        (state / "receipt.tsv").write_text("gui/501\tcom.apple.duetexpertd\ttrue\nsystem\tcom.apple.prngseedd\tdefault\n")
        r_dry_r2 = h.run("--dry-run")
        assert r_dry_r2.returncode == 0 and f"R2     one-time enable: {len(R2)} of {len(R2)} " in r_dry_r2.stdout and not r2_file.exists(), r_dry_r2.stdout
        start = len(h.db()["calls"])
        r_r2 = h.run("--apply")
        assert r_r2.returncode == 0 and " r2=1" in r_r2.stdout, r_r2.stdout + r_r2.stderr
        db = h.db()
        assert db["disabled"]["uid/501"]["com.apple.duetexpertd"] == "enabled"
        assert "com.apple.duetexpertd" in db["loaded"]["gui/501"]
        assert "com.apple.duetexpertd" not in (state / "receipt.tsv").read_text()
        assert "gui/501\tcom.apple.duetexpertd\ttrue\n" in r2_file.read_text()
        # Owner later disables duetexpertd manually -> subsequent --apply and --rollback leave it disabled.
        db["disabled"]["uid/501"]["com.apple.duetexpertd"] = "disabled"
        db["loaded"]["gui/501"].remove("com.apple.duetexpertd")
        h.save(db)
        start = len(h.db()["calls"])
        r_r2_again = h.run("--apply")
        assert r_r2_again.returncode == 0 and " r2=" not in r_r2_again.stdout, r_r2_again.stdout
        assert h.db()["disabled"]["uid/501"]["com.apple.duetexpertd"] == "disabled"
        assert "com.apple.duetexpertd" not in h.db()["loaded"]["gui/501"]

        # b. Boot before login (gui/501 and user/501 absent -> waits for login pass, then Aqua pass enables + bootstraps).
        fresh(gui=False, user=False,
              disabled={"uid/501": {"com.apple.duetexpertd": "disabled"}},
              loaded={"system": ["com.apple.mobileactivationd"], "gui/501": []})
        (state / "receipt.tsv").write_text("gui/501\tcom.apple.duetexpertd\tfalse\n")
        r_boot_r2 = h.run("--profile", "minimal", "--boot")
        assert r_boot_r2.returncode == 0 and " r2=1" in r_boot_r2.stdout, r_boot_r2.stdout + r_boot_r2.stderr
        db = h.db()
        assert db["disabled"]["uid/501"]["com.apple.duetexpertd"] == "enabled"
        assert "com.apple.duetexpertd" in db["loaded"]["gui/501"]
        assert "com.apple.duetexpertd" not in (state / "receipt.tsv").read_text()

        # 16. Measured on a tablet 2026-12-19: Siri AI (com.apple.campo) had started while duetexpertd was
        #     disabled; after duetexpertd was enabled and running, the Apps grid stayed empty (every request
        #     answered NSCocoaErrorDomain 4099, no new lookup) until com.apple.campo was restarted. So an R2
        #     enable in a GUI session that is already up restarts the loaded clients once; and --status reads
        #     DRIFT when a label R2 says it restored is disabled again or not loaded in the live session.
        def campo_kicks(start):
            return [c for c in h.db()["calls"][start:] if c[0] == "kickstart"]

        # a. Live gui/501 with Siri AI loaded: one kickstart of com.apple.campo, after the bootstrap.
        fresh(disabled={"uid/501": {"com.apple.duetexpertd": "disabled"}},
              loaded={"system": ["com.apple.mobileactivationd"], "gui/501": ["com.apple.weatherd", "com.apple.campo"]})
        start = len(h.db()["calls"])
        r_kick = h.run("--apply")
        assert r_kick.returncode == 0 and " r2=1" in r_kick.stdout, r_kick.stdout + r_kick.stderr
        calls = h.db()["calls"][start:]
        assert campo_kicks(start) == [["kickstart", "-k", "gui/501/com.apple.campo"]], calls
        boot_at = next(i for i, c in enumerate(calls) if c[0] == "bootstrap" and c[2].endswith("com.apple.duetexpertd.plist"))
        kick_at = next(i for i, c in enumerate(calls) if c[0] == "kickstart")
        assert boot_at < kick_at, calls
        assert "restarted gui/501/com.apple.campo" in r_kick.stdout, r_kick.stdout
        # Settled: the next apply restarts nothing.
        start = len(h.db()["calls"])
        assert h.run("--apply").returncode == 0 and campo_kicks(start) == []
        r_st = h.run("--status")
        assert r_st.returncode == 0 and "DRIFT" not in r_st.stdout, r_st.stdout

        # b. The service was already enabled (override enabled or default): nothing is restarted.
        fresh(disabled={"uid/501": {"com.apple.duetexpertd": "enabled"}},
              loaded={"system": ["com.apple.mobileactivationd"],
                      "gui/501": ["com.apple.duetexpertd", "com.apple.campo"]})
        start = len(h.db()["calls"])
        assert h.run("--apply").returncode == 0 and campo_kicks(start) == []

        # c. Siri AI not loaded (it starts later and looks the service up fresh): no restart, no failure.
        fresh(disabled={"uid/501": {"com.apple.duetexpertd": "disabled"}},
              loaded={"system": ["com.apple.mobileactivationd"], "gui/501": ["com.apple.weatherd"]})
        start = len(h.db()["calls"])
        r_none = h.run("--apply")
        assert r_none.returncode == 0 and " r2=1" in r_none.stdout and campo_kicks(start) == [], r_none.stdout

        # d. A failed restart is reported and does not fail the policy run or reopen the R2 line.
        fresh(disabled={"uid/501": {"com.apple.duetexpertd": "disabled"}},
              loaded={"system": ["com.apple.mobileactivationd"], "gui/501": ["com.apple.campo"]},
              fail_ops=["kickstart:gui/501/com.apple.campo"])
        r_kf = h.run("--apply")
        assert r_kf.returncode == 0 and "WARN gui/501/com.apple.campo" in r_kf.stdout, r_kf.stdout + r_kf.stderr
        assert "gui/501\tcom.apple.duetexpertd\ttrue\n" in r2_file.read_text()

        # e. --status: a label R2 restored reads DRIFT (exit 1) when something disabled it again (on the
        #    tablet: the older installed copy of this helper, which still listed it); enabled, it passes.
        fresh(disabled={"uid/501": {"com.apple.duetexpertd": "disabled"}},
              loaded={"system": ["com.apple.mobileactivationd"], "gui/501": ["com.apple.weatherd"]})
        assert h.run("--apply").returncode == 0
        r_ok = h.run("--status")
        assert r_ok.returncode == 0 and "PASS" in r_ok.stdout and "DRIFT" not in r_ok.stdout, r_ok.stdout
        db = h.db()
        db["disabled"]["uid/501"]["com.apple.duetexpertd"] = "disabled"
        db["loaded"]["gui/501"].remove("com.apple.duetexpertd")
        h.save(db)
        r_dis = h.run("--status")
        assert r_dis.returncode == 1 and "DRIFT gui/501/com.apple.duetexpertd override=true (R2 restored it" in r_dis.stdout, r_dis.stdout

        # e2. A job whose load fails now: enabled is what lasts, so it is a WARN; the line settles, the run passes and the
        #     login pass is not skipped (2026-12-26: with many labels one failing load must not hold up the others).
        fresh(gui=False, user=False, disabled={"uid/501": {"com.apple.duetexpertd": "disabled"}},
              loaded={"system": ["com.apple.mobileactivationd"], "gui/501": []},
              fail_ops=["bootstrap:gui/501/com.apple.duetexpertd"])
        r_wb = h.run("--boot")
        assert r_wb.returncode == 0 and "WARN gui/501/com.apple.duetexpertd: enabled, but not loaded now" in r_wb.stdout, r_wb.stdout
        assert "FAIL" not in r_wb.stdout and h.db()["disabled"]["uid/501"]["com.apple.duetexpertd"] == "enabled"
        assert "gui/501\tcom.apple.duetexpertd\ttrue" in r2_file.read_text()

        # e3. The state between an install and the next boot: --status counts a label that waits for its enable once,
        #     as R2 pending, and does not announce that its recorded `true` would come back.
        fresh(disabled={"uid/501": {"com.apple.duetexpertd": "disabled"}})
        (state / "receipt.tsv").write_text("gui/501\tcom.apple.duetexpertd\ttrue\n")
        r_w = h.run("--status")
        assert r_w.returncode == 0 and "RETIRE" not in r_w.stdout and "R2 pending: the one-time enable of" in r_w.stdout, r_w.stdout
        assert "RETIRE" not in h.run("--dry-run").stdout

        # f. --status as the console user: the records are root's, so an applied policy has no readable
        #    receipt. It says so (exit 2); it does not claim NOT_APPLIED (the tablet's answer on 2026-12-19).
        state = h.root / "private/var/db/piano-userland/boot-quiet"
        if os.geteuid() != 0:
            mode = state.stat().st_mode & 0o7777
            state.chmod(0)
            try:
                r_user = h.run("--status")
            finally:
                state.chmod(mode)
            assert r_user.returncode == 2 and "UNREADABLE" in r_user.stdout and "sudo" in r_user.stdout, r_user.stdout
            assert "NOT_APPLIED" not in r_user.stdout, r_user.stdout
        fresh()
        r_none = h.run("--status")   # really never applied: the old answer stands
        assert r_none.returncode == 1 and "NOT_APPLIED" in r_none.stdout, r_none.stdout

    print("PARTS 14 TO 16 PASSED (piano-boot-quiet.sh)")


def former_policy(path):
    """The policy as installed before 2026-12-27: this helper with the 21 agents and the two system jobs still on its lists."""
    text = SCRIPT.read_text()
    for old, new in (("SYS_BROKEN='\n", "SYS_BROKEN='\n" + "\n".join(R2_SYSTEM) + "\n"),
                     ("GUI_TELEMETRY='\n", "GUI_TELEMETRY='\n" + "\n".join(RESTORED_GUI) + "\n"),
                     ("R2_SYS='\n" + "\n".join(R2_SYSTEM) + "\n", "R2_SYS='\n")):
        assert text.count(old) == 1, old
        text = text.replace(old, new)
    path.write_text(text)
    return path


def restore_tests(part):
    """17. The restore of 2026-12-27 on an installed system: the 21 agents by their receipt, the two system jobs once.
    The three parts share nothing, so they run side by side."""
    tips, game = "com.apple.tipsd", "com.apple.gamed"
    given = [label for label in RESTORED_GUI if label != tips]
    held = {(dom, label) for dom, name in (("system", ("SYS_BROKEN", "SYS_TELEMETRY")), ("gui/501", ("GUI_BROKEN", "GUI_TELEMETRY")))
            for label in script_list(*name)}
    with tempfile.TemporaryDirectory(prefix="test-boot-quiet-restore-") as td:
        h = Harness(Path(td))
        old = former_policy(Path(td) / "former.sh")
        state = h.root / "private/var/db/piano-userland/boot-quiet"

        def receipt():
            rows = [line.split("\t") for line in (state / "receipt.tsv").read_text().splitlines()]
            return {(dom, label): orig for dom, label, orig in rows}

        def writes(start):
            """(operation, label) of the launchctl calls since start that change something."""
            return [(c[0], c[-1].rsplit("/", 1)[-1].removesuffix(".plist")) for c in h.db()["calls"][start:]
                    if c[0] not in ("print", "print-disabled")]

        def is_on(label, table="uid/501", dom="gui/501"):
            db = h.db()
            return db["disabled"].get(table, {}).get(label) != "disabled" and label in db["loaded"][dom]

        def installed(originals, **db):
            """An installed system without running the former helper: its receipt, and everything it names off."""
            shutil.rmtree(state, ignore_errors=True)
            state.mkdir(parents=True)
            (state / "receipt.tsv").write_text("".join(f"{dom}\t{label}\t{orig}\n" for (dom, label), orig in originals.items()))
            h.reset_db(disabled={"system": {label: "disabled" for dom, label in originals if dom == "system"},
                                 "uid/501": {label: "disabled" for dom, label in originals if dom != "system"}},
                       loaded={"system": ["com.apple.mobileactivationd"], "gui/501": ["com.apple.weatherd"]}, **db)

        # The five that stay on a list are exactly the ones named as open; with the restored ones they are the 28.
        assert {(dom, label) for dom, labels in STILL_HELD.items() for label in labels} <= held
        assert len(RESTORED_GUI) == 21 and len(set(RESTORED_GUI) | set(R2_SYSTEM) | {l for v in STILL_HELD.values() for l in v}) == 28

        if part == "upgrade":
            # a. The former helper on a system where a person had Tips off, then this one: 20 agents and the two system jobs are
            #    enabled and loaded; no launchctl write names Tips; ads, search feedback, telemetry and Live Text stay off.
            h.reset_db(disabled={"uid/501": {tips: "disabled", "com.apple.newsd": "enabled"}},
                       loaded={"system": ["com.apple.nfcd"], "gui/501": [game, "com.apple.newsd", "com.apple.weatherd"]})
            r = h.run("--apply", script=old)
            assert r.returncode == 0 and f"PASS applied={len(held) + 23} " in r.stdout, r.stdout + r.stderr
            assert receipt()["gui/501", tips] == "true" and receipt()["gui/501", game] == "default"
            assert not is_on(game) and not is_on("com.apple.nfcd", "system", "system")
            r = h.run("--status")
            assert r.returncode == 0 and f"RETIRE pending gui/501/{tips}: no list names it; next apply: left as it is" in r.stdout, r.stdout
            assert f"RETIRE pending gui/501/{game}: no list names it; next apply: back to default" in r.stdout, r.stdout
            start = len(h.db()["calls"])
            r = h.run("--apply")
            assert r.returncode == 0 and "retired=20" in r.stdout and " r2=2" in r.stdout, r.stdout + r.stderr
            assert "WARN" not in r.stdout and f"left gui/501/{tips} as it is" in r.stdout, r.stdout
            assert all(is_on(label) for label in given) and all(is_on(label, "system", "system") for label in R2_SYSTEM)
            assert h.db()["disabled"]["uid/501"][tips] == "disabled" and not [w for w in writes(start) if w[1] == tips], writes(start)
            assert set(receipt()) == held, receipt()
            for dom, labels in STILL_HELD.items():
                assert all(h.db()["disabled"]["system" if dom == "system" else "uid/501"][label] == "disabled" for label in labels)
            assert not [w for w in writes(start) if w[0] == "bootout" and w[1] != "com.apple.mobileactivationd"], writes(start)

            # b. The next boots write nothing about them. An agent that exited normally (loaded, idle, last exit 0) or was
            #    unloaded is no drift and is not started; one a person switches off afterwards stays off.
            settled, start = receipt(), len(h.db()["calls"])
            db = h.db()
            db["loaded"]["gui/501"].remove("com.apple.suggestd")
            db["disabled"]["uid/501"]["com.apple.newsd"] = "disabled"
            h.save(db)
            with h.db_path.open("a") as f:
                f.write(f"idle gui/501 {game}\n")
            for _ in range(2):
                r = h.run("--apply")
                assert r.returncode == 0 and "retired=" not in r.stdout and " r2=" not in r.stdout, r.stdout
            assert not [w for w in writes(start) if w[1] in RESTORED_GUI + R2_SYSTEM], writes(start)
            assert receipt() == settled and h.db()["disabled"]["uid/501"]["com.apple.newsd"] == "disabled"
            r = h.run("--status")
            assert r.returncode == 0 and f"PASS ok={len(held)} drift=0" in r.stdout and "RETIRE" not in r.stdout, r.stdout
            h.save(h.db())   # drops the idle mark

            # c. The former helper again (a kit rollback) switches them off; this one gives them back again, not Tips or News.
            assert h.run("--apply", script=old).returncode == 0
            assert not is_on(game) and receipt()["gui/501", tips] == receipt()["gui/501", "com.apple.newsd"] == "true"
            r = h.run("--apply")
            assert r.returncode == 0 and "retired=21" in r.stdout, r.stdout   # 19 agents and the two settled system jobs
            assert is_on(game) and is_on("com.apple.nfcd", "system", "system")
            assert h.db()["disabled"]["uid/501"][tips] == h.db()["disabled"]["uid/501"]["com.apple.newsd"] == "disabled"

            # d. --rollback gives back what is still held and leaves the restored ones and Tips as they are.
            start = len(h.db()["calls"])
            r = h.run("--rollback")
            assert r.returncode == 0 and f"RESTORED count={len(held)}" in r.stdout and not (state / "receipt.tsv").exists(), r.stdout
            assert not [w for w in writes(start) if w[1] in RESTORED_GUI + R2_SYSTEM], writes(start)
            assert is_on(game) and is_on("com.apple.mediaanalysisd") and h.db()["disabled"]["uid/501"][tips] == "disabled"

        if part == "login":
            # e. Boot before login. The system pass gives the two system jobs back, one of them recorded `true` by the old seed;
            #    the agents wait for the login pass. One that does not load now is a WARN and holds up nobody.
            installed({("system", "com.apple.nfcd"): "true", ("system", "com.apple.accessoryupdaterd"): "default",
                       ("gui/501", game): "default", ("gui/501", "com.apple.peopled"): "false", ("gui/501", tips): "true"},
                      gui=False, user=False, fail_ops=[f"bootstrap:gui/501/{game}"])
            r = h.run("--boot")
            first, second = r.stdout.split("PENDING applied=", 1)
            assert r.returncode == 0 and "restored system/com.apple.nfcd" in first and game not in first, r.stdout + r.stderr
            assert f"WARN gui/501/{game}: enabled, but not loaded now" in second and "retired=2" in second and "PASS" in second, r.stdout
            assert h.db()["disabled"]["uid/501"][game] == "enabled" and is_on("com.apple.peopled")
            assert all(is_on(label, "system", "system") for label in R2_SYSTEM) and set(receipt()) == held

        if part == "failure":
            # f. A failing enable keeps its entry and is tried again; the others are given back. An agent recorded `true` that
            #    somebody enabled since the last boot stays enabled.
            installed({("gui/501", game): "default", ("gui/501", "com.apple.peopled"): "default", ("gui/501", tips): "true"},
                      fail_ops=[f"enable:gui/501/{game}"])
            db = h.db()
            db["disabled"]["uid/501"][tips] = "enabled"
            h.save(db)
            r = h.run("--apply")
            assert r.returncode == 1 and f"FAIL gui/501/{game}: launchctl enable failed" in r.stdout and "errors=1" in r.stdout, r.stdout
            assert is_on("com.apple.peopled") and receipt()["gui/501", game] == "default" and ("gui/501", tips) not in receipt()
            db = h.db()
            db["fail_ops"] = []
            h.save(db)
            r = h.run("--apply")
            assert r.returncode == 0 and "retired=1" in r.stdout and is_on(game), r.stdout
            assert h.db()["disabled"]["uid/501"][tips] == "enabled"

            # g. The plan names every label it still holds, each with its reason.
            r = h.run("--include-home", "--dry-run")
            plan = {line.split()[2]: line for line in r.stdout.splitlines() if line.split()[0] in ("PLAN", "BEST")}
            assert set(plan) == {label for _, label in held} | {HOME, "com.apple.mobileactivationd"}, r.stdout
            assert all(line.endswith(")") for line in plan.values()) and "no reason recorded" not in r.stdout, r.stdout

    print(f"PART 17 {part} PASSED (piano-boot-quiet.sh)")


if __name__ == "__main__":
    # Independent harnesses, each in its own folder.
    with ProcessPoolExecutor(5) as pool:
        for job in [pool.submit(run_tests), pool.submit(one_time_tests),
                    *(pool.submit(restore_tests, part) for part in ("upgrade", "login", "failure"))]:
            job.result()
    print("ALL 17 HOST UNIT TESTS PASSED (piano-boot-quiet.sh)")
