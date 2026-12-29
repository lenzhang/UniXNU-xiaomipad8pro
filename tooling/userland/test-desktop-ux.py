#!/usr/bin/env python3
"""Host unit tests for piano-desktop-ux.sh (strictly offline, stub launchctl).

The entry table under test (2026-12-02 Codex P1 fix): each entry names its launchd label and its plist file stem
separately — GamePolicyAgent is a gui LaunchAgent, not a system daemon, and WindowManager's live label
(com.apple.WindowManager.agent) differs from its plist file name (com.apple.WindowManager.plist).
"""
import json
import os
import plistlib
import shutil
import subprocess
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
SCRIPT = HERE / "piano-desktop-ux.sh"
SYS = [("com.apple.GameController.gamecontrollerd", "com.apple.GameController.gamecontrollerd")]
GUI = [("com.apple.GamePolicyAgent", "com.apple.GamePolicyAgent"),
       ("com.apple.WindowManager.agent", "com.apple.WindowManager"),
       ("com.apple.usernoted", "com.apple.usernoted"),
       ("com.apple.chronod", "com.apple.chronod")]

# The unit's limits: bootstrap only; it must never enable (that writes over a launchctl disable), disable, boot out or unload anything.
FORBIDDEN = ("enable ", "disable ", "bootout", "killall", "pkill", "launchctl remove", "SIGSTOP")

LAUNCHCTL_STUB = r'''#!/usr/bin/env python3
import json, os, re, sys
from pathlib import Path

db_path = Path(os.environ["STUB_DB"])
db = json.loads(db_path.read_text())
args = sys.argv[1:]
db["calls"].append(" ".join(args))

def save():
    db_path.write_text(json.dumps(db, indent=2, sort_keys=True))

def split(target):
    parts = target.split("/")
    if parts[0] in ("gui", "user"):
        if len(parts) >= 3:
            return f"{parts[0]}/{parts[1]}", "/".join(parts[2:])
        return target, None
    dom, _, lbl = target.partition("/")
    return dom, lbl

cmd = args[0]
if cmd == "enable":
    dom, lbl = split(args[1])
    if dom not in db["domains"]:
        sys.exit(125)
    db["enabled"].setdefault(dom, {})[lbl] = True
    save(); sys.exit(0)
if cmd == "print-disabled":
    save()
    if args[1] not in db["domains"]:
        sys.exit(125)
    for lbl, on in db["enabled"].get(args[1], {}).items():
        print(f'\t\t"{lbl}" => {"enabled" if on else "disabled"}')
    sys.exit(0)
if cmd == "print":
    save()
    dom, lbl = split(args[1])
    if dom not in db["domains"] or (lbl and lbl not in db["loaded"].get(dom, [])):
        sys.exit(113)
    print(f"{args[1]} = {{ state = running }}"); sys.exit(0)
if cmd == "bootstrap":
    dom, _ = split(args[1])
    plist = Path(args[2])
    text = plist.read_text()
    m = re.search(r"<key>Label</key>\s*<string>([^<]+)</string>", text)   # launchd takes the label from the plist
    lbl = m.group(1) if m else plist.stem
    if dom not in db["domains"] or not plist.is_file():
        sys.exit(5)
    if db["enabled"].get(dom, {}).get(lbl) is False:
        sys.exit(119)
    if lbl not in db["loaded"].setdefault(dom, []):
        db["loaded"][dom].append(lbl); save()
    sys.exit(0)
sys.exit(2)
'''


def plist_body(label):
    return (f'<?xml version="1.0" encoding="UTF-8"?>\n<plist version="1.0">'
            f'<dict><key>Label</key><string>{label}</string></dict></plist>\n')


class Harness:
    def __init__(self, tmp: Path):
        self.root = tmp / "root"
        self.bin = tmp / "bin"
        self.bin.mkdir()
        (self.root / "System/Library/LaunchDaemons").mkdir(parents=True)
        (self.root / "System/Library/LaunchAgents").mkdir(parents=True)
        for label, stem in SYS:
            (self.root / "System/Library/LaunchDaemons" / f"{stem}.plist").write_text(plist_body(label))
        for label, stem in GUI:
            (self.root / "System/Library/LaunchAgents" / f"{stem}.plist").write_text(plist_body(label))
        p = self.bin / "launchctl"
        p.write_text(LAUNCHCTL_STUB)
        p.chmod(0o755)
        lg = self.bin / "logger"
        lg.write_text("#!/bin/sh\nexit 0\n")
        lg.chmod(0o755)
        self.db_path = tmp / "db.json"
        self.reset_db()

    def reset_db(self, *, domains=("system", "gui/501"), loaded=None):
        data = {
            "domains": list(domains),
            "enabled": {},
            "loaded": {d: list(loaded or []) for d in domains},
            "calls": [],
        }
        self.db_path.write_text(json.dumps(data, indent=2))

    def calls(self):
        return json.loads(self.db_path.read_text())["calls"]

    def db(self):
        return json.loads(self.db_path.read_text())

    def run(self, *args, uid=None):
        env = dict(os.environ)
        env["PATH"] = f"{self.bin}:/usr/bin:/bin"
        env["PIANO_USERLAND_ROOT"] = str(self.root)
        env["STUB_DB"] = str(self.db_path)
        if uid:
            env["PIANO_DESKTOP_UX_UID"] = str(uid)
        return subprocess.run(["/bin/sh", str(SCRIPT), *args], env=env, capture_output=True, text=True, timeout=45)


def run_tests():
    r = subprocess.run(["/bin/sh", "-n", str(SCRIPT)], capture_output=True, text=True)
    assert r.returncode == 0, f"/bin/sh -n failed: {r.stderr}"
    if shutil.which("dash"):
        r = subprocess.run(["dash", "-n", str(SCRIPT)], capture_output=True, text=True)
        assert r.returncode == 0, f"dash -n failed: {r.stderr}"

    with tempfile.TemporaryDirectory(prefix="test-desktop-ux-") as td:
        h = Harness(Path(td))

        # 1. Fresh system with a live gui/501 session: every job file bootstrapped, no override written,
        #    the label used for print and the exact plist path for bootstrap.
        r = h.run()
        assert r.returncode == 0, r.stdout + r.stderr
        db = h.db()
        for label, stem in SYS:
            assert label in db["loaded"]["system"], label
        for label, stem in GUI:
            assert label in db["loaded"]["gui/501"], label
        calls = h.calls()
        assert db["enabled"] == {}, db["enabled"]
        assert "print gui/501/com.apple.WindowManager.agent" in calls, calls
        assert f"bootstrap gui/501 {h.root}/System/Library/LaunchAgents/com.apple.WindowManager.plist" in calls, calls
        assert f"bootstrap system {h.root}/System/Library/LaunchDaemons/com.apple.GameController.gamecontrollerd.plist" in calls, calls
        # GamePolicyAgent went to the gui domain, never to system
        assert not [c for c in calls if "GamePolicyAgent" in c and "LaunchDaemons" in c], calls
        assert not [c for c in calls if c.startswith("bootstrap system") and "GamePolicyAgent" in c], calls
        for c in calls:
            for f in FORBIDDEN:
                assert f not in c, (f, c)

        # 2. Idempotent second run: nothing bootstrapped again.
        before = list(h.calls())
        r2 = h.run()
        assert r2.returncode == 0, r2.stdout + r2.stderr
        assert not [c for c in h.calls()[len(before):] if c.startswith("bootstrap")], h.calls()[len(before):]

        # 3. No GUI session: launchd loads the agents itself at the next login.
        h.reset_db(domains=("system",))
        r3 = h.run()
        assert r3.returncode == 0, r3.stdout + r3.stderr
        db = h.db()
        assert db["enabled"] == {}, db["enabled"]
        assert not [c for c in h.calls() if c.startswith("bootstrap gui")], h.calls()

        # 4. A missing job file is skipped without failing the run (system and gui alike).
        h.reset_db()
        (h.root / "System/Library/LaunchAgents/com.apple.GamePolicyAgent.plist").unlink()
        (h.root / "System/Library/LaunchAgents/com.apple.WindowManager.plist").unlink()
        r4 = h.run()
        assert r4.returncode == 0, r4.stdout + r4.stderr
        db = h.db()
        assert "com.apple.GameController.gamecontrollerd" in db["loaded"]["system"]
        assert "com.apple.GamePolicyAgent" not in db["loaded"]["gui/501"]
        assert "com.apple.WindowManager.agent" not in db["loaded"]["gui/501"]
        assert "com.apple.usernoted" in db["loaded"]["gui/501"]
        (h.root / "System/Library/LaunchAgents/com.apple.GamePolicyAgent.plist").write_text(plist_body("com.apple.GamePolicyAgent"))
        (h.root / "System/Library/LaunchAgents/com.apple.WindowManager.plist").write_text(plist_body("com.apple.WindowManager.agent"))

        # 5. Another uid: PIANO_DESKTOP_UX_UID moves the gui domain.
        h.reset_db(domains=("system", "gui/502"))
        r5 = h.run(uid=502)
        assert r5.returncode == 0, r5.stdout + r5.stderr
        db = h.db()
        assert set(db["loaded"]["gui/502"]) == {label for label, _ in GUI}, db["loaded"]

        # 6. --status changes nothing beyond prints.
        h.reset_db()
        h.run()
        n = len(h.calls())
        r6 = h.run("--status")
        assert r6.returncode == 0 and "GamePolicyAgent" in r6.stdout and "gui/501" in r6.stdout
        assert "WindowManager.agent" in r6.stdout
        assert len(h.calls()) == n + 5  # one system print + four gui prints

        # 7. A job the owner disabled stays disabled and unloaded, boot after boot; --status says so.
        h.reset_db()
        db = h.db()
        db["enabled"] = {"gui/501": {"com.apple.chronod": False}}
        h.db_path.write_text(json.dumps(db))
        for _ in range(2):
            assert h.run().returncode == 0
            assert h.db()["enabled"] == {"gui/501": {"com.apple.chronod": False}}, h.db()["enabled"]
            assert set(h.db()["loaded"]["gui/501"]) == {label for label, _ in GUI} - {"com.apple.chronod"}, h.db()["loaded"]
        assert "com.apple.chronod disabled (gui/501)" in h.run("--status").stdout

        # 8. The kill switch changes nothing (including clean-desktop seeding when local users are present).
        users_dir = h.root / "private/var/db/dslocal/nodes/Default/users"
        users_dir.mkdir(parents=True, exist_ok=True)
        home501 = h.root / "var/homes/first"
        byhost501 = home501 / "Library/Preferences/ByHost"
        byhost501.mkdir(parents=True, exist_ok=True)
        home502 = h.root / "var/homes/second"
        home502.mkdir(parents=True, exist_ok=True)
        (users_dir / "root.plist").write_bytes(plistlib.dumps({"uid": ["0"], "gid": ["0"], "home": ["/var/root"]}))
        (users_dir / "_daemon.plist").write_bytes(plistlib.dumps({"uid": ["248"], "gid": ["248"], "home": ["/var/empty"]}))
        (users_dir / "empty503.plist").write_bytes(plistlib.dumps({"uid": ["503"], "gid": ["20"], "home": ["/var/empty"]}))
        (users_dir / "owner.plist").write_bytes(plistlib.dumps({"uid": ["501"], "gid": ["20"], "home": ["/var/homes/first"]}))
        (users_dir / "second.plist").write_bytes(plistlib.dumps({"uid": ["502"], "gid": ["20"], "home": ["/var/homes/second"]}))

        lw501 = home501 / "Library/Preferences/com.apple.loginwindow.plist"
        gp501 = home501 / "Library/Preferences/.GlobalPreferences.plist"
        bh_relaunch = byhost501 / "com.apple.loginwindow.11111111-2222-3333-4444-555555555555.plist"
        bh_clean = byhost501 / "com.apple.loginwindow.AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE.plist"
        lw501.write_bytes(plistlib.dumps({
            "TALLogoutSavesState": True,
            "LoginwindowLaunchesRelaunchApps": True,
            "KeptKey": "preserved",
        }, fmt=plistlib.FMT_BINARY))
        gp501.write_bytes(plistlib.dumps({
            "NSQuitAlwaysKeepsWindows": True,
            "AppleLanguages": ["zh-Hans-CN"],
        }, fmt=plistlib.FMT_BINARY))
        bh_relaunch.write_bytes(plistlib.dumps({
            "TALAppsToRelaunchAtLogin": [{"BundleID": "com.kingsoft.wpsoffice.mac"}, {"BundleID": "com.apple.Safari"}],
            "ByHostKept": 42,
        }, fmt=plistlib.FMT_BINARY))
        bh_clean.write_bytes(plistlib.dumps({"Unrelated": "intact"}, fmt=plistlib.FMT_BINARY))

        sys_lw = h.root / "Library/Preferences/com.apple.loginwindow.plist"
        sys_lw.parent.mkdir(parents=True, exist_ok=True)
        sys_lw.write_bytes(plistlib.dumps({
            "autoLoginUser": "owner",
            "accessibilitySettings": {"virtualKeyboardOnOff": True, "AssistiveControlType": 2},
        }, fmt=plistlib.FMT_BINARY))
        root_prefs = h.root / "private/var/root/Library/Preferences"
        root_prefs.mkdir(parents=True, exist_ok=True)
        root_ua = root_prefs / "com.apple.universalaccess.plist"
        root_ac = root_prefs / "com.apple.AssistiveControl.plist"
        root_ua.write_bytes(plistlib.dumps({
            "virtualKeyboardOnOff": True,
            "virtualKeyboardEnabledByAccessibility": True,
            "reduceTransparency": True,
        }, fmt=plistlib.FMT_BINARY))
        root_ac.write_bytes(plistlib.dumps({"AccessibilityEnabled": True, "PanelFrame": "kept"}, fmt=plistlib.FMT_BINARY))
        ua501 = home501 / "Library/Preferences/com.apple.universalaccess.plist"
        ac501 = home501 / "Library/Preferences/com.apple.AssistiveControl.plist"
        ua501.write_bytes(plistlib.dumps({
            "virtualKeyboardOnOff": True,
            "virtualKeyboardEnabledByAccessibility": True,
            "dwellEnabled": True,
        }, fmt=plistlib.FMT_BINARY))
        ac501.write_bytes(plistlib.dumps({"AccessibilityEnabled": True, "CustomPanel": 1}, fmt=plistlib.FMT_BINARY))

        state = h.root / "private/var/db/piano-userland/desktop-ux"
        state.mkdir(parents=True, exist_ok=True)
        receipt = state / "clean-desktop-v100"
        osk_receipt = state / "clean-osk-v110"
        (state / "off").touch()
        h.reset_db()
        r8 = h.run()
        assert r8.returncode == 0, r8.stdout + r8.stderr
        assert h.calls() == [], h.calls()
        assert "kill switch" in (state / "log").read_text()
        assert not receipt.exists() and not osk_receipt.exists()
        assert plistlib.loads(lw501.read_bytes())["TALLogoutSavesState"] is True
        assert "TALAppsToRelaunchAtLogin" in plistlib.loads(bh_relaunch.read_bytes())
        assert "accessibilitySettings" in plistlib.loads(sys_lw.read_bytes())
        assert plistlib.loads(ua501.read_bytes())["virtualKeyboardOnOff"] is True

        # 9. Clean empty desktop + v1.1.0 OSK retirement one-time upgrade seeding: once kill switch is removed, every
        #    local user (uid >= 501) gets TALLogoutSavesState=false, LoginwindowLaunchesRelaunchApps=false,
        #    NSQuitAlwaysKeepsWindows=false, ByHost TALAppsToRelaunchAtLogin cleared, and lingering v1.0.0 Accessibility
        #    Keyboard flags removed while preserving dwellEnabled / reduceTransparency / autoLoginUser.
        (state / "off").unlink()
        h.reset_db()
        r9 = h.run()
        assert r9.returncode == 0, r9.stdout + r9.stderr
        assert receipt.is_file() and osk_receipt.is_file()
        assert plistlib.loads(sys_lw.read_bytes()) == {"autoLoginUser": "owner"}
        assert plistlib.loads(root_ua.read_bytes()) == {"reduceTransparency": True}
        assert plistlib.loads(root_ac.read_bytes()) == {"PanelFrame": "kept"}
        assert plistlib.loads(ua501.read_bytes()) == {"dwellEnabled": True}
        assert plistlib.loads(ac501.read_bytes()) == {"CustomPanel": 1}
        assert not (home502 / "Library/Preferences/com.apple.universalaccess.plist").exists()
        assert plistlib.loads(lw501.read_bytes()) == {
            "TALLogoutSavesState": False,
            "LoginwindowLaunchesRelaunchApps": False,
            "KeptKey": "preserved",
        }
        assert plistlib.loads(gp501.read_bytes()) == {
            "NSQuitAlwaysKeepsWindows": False,
            "AppleLanguages": ["zh-Hans-CN"],
        }
        assert plistlib.loads(bh_relaunch.read_bytes()) == {"ByHostKept": 42}
        assert plistlib.loads(bh_clean.read_bytes()) == {"Unrelated": "intact"}
        # uid 502 (which started with no ~/Library/Preferences) also got both clean-desktop plists created.
        lw502 = home502 / "Library/Preferences/com.apple.loginwindow.plist"
        gp502 = home502 / "Library/Preferences/.GlobalPreferences.plist"
        assert plistlib.loads(lw502.read_bytes()) == {
            "TALLogoutSavesState": False,
            "LoginwindowLaunchesRelaunchApps": False,
        }
        assert plistlib.loads(gp502.read_bytes()) == {"NSQuitAlwaysKeepsWindows": False}
        assert not (h.root / "var/root/Library").exists() and not (h.root / "var/empty/Library").exists()

        # 10. Idempotent one-time receipt: if a user later turns Resume back on, subsequent boots keep their choice.
        lw501.write_bytes(plistlib.dumps({"TALLogoutSavesState": True, "LoginwindowLaunchesRelaunchApps": True}))
        gp501.write_bytes(plistlib.dumps({"NSQuitAlwaysKeepsWindows": True}))
        bh_relaunch.write_bytes(plistlib.dumps({"TALAppsToRelaunchAtLogin": [{"BundleID": "com.apple.TextEdit"}]}))
        r10 = h.run()
        assert r10.returncode == 0, r10.stdout + r10.stderr
        assert plistlib.loads(lw501.read_bytes())["TALLogoutSavesState"] is True
        assert plistlib.loads(gp501.read_bytes())["NSQuitAlwaysKeepsWindows"] is True
        assert len(plistlib.loads(bh_relaunch.read_bytes())["TALAppsToRelaunchAtLogin"]) == 1

    print("ALL 10 HOST UNIT TESTS PASSED (piano-desktop-ux.sh)")


if __name__ == "__main__":
    run_tests()
