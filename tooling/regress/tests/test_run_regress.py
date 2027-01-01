#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The read-back suite's own tests, with no tablet: checks.tsv against this tree, then run-regress.py against a fake ssh
(tests/fake_ssh.py) whose answers are lines captured on the installed systems (the menu-join row's are the code's format:
no boot has printed its accepted SET 20 line yet, and its command is run here with stubs)."""
import importlib.util
import io
import json
import os
import re
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
CHECKS = HERE.parent / "checks.tsv"
CREDENTIAL = "fake-test-credential"

spec = importlib.util.spec_from_file_location("run_regress", HERE.parent / "run-regress.py")
regress = importlib.util.module_from_spec(spec)
spec.loader.exec_module(regress)
STARTUP_ROW = next(check for check in regress.load_checks(CHECKS)
                   if check.id == "startup-two-helpers-no-login-items")
JOIN_ROW = next(check for check in regress.load_checks(CHECKS) if check.id == "wifi-menu-join-600-ping")


# ---- lines as the installed systems printed them (the known-positive form and the form each fix removes) ----
FLIP = ("[  {t}]: NativeGopDisplay: flip mode: {flips} swaps flipped (no copy, no refresh copies; {flips} '&BGA' plane 0), "
        "{copies} copied (PianoDpu refused them, is not serving, or a cursor was on the panel: {forced}); surface maps: 0 prepared "
        "read-only, 0 failed; cursor_plane=on plane_swaps=8 plane_moves=0 plane_surface_changes=7 plane_seed_changes=0 "
        "plane_cache_mode=0x400 refusals={refusals}")
FLIPS = {
    "fixed": [FLIP.format(t=185.268492, flips=2281, copies=3, forced=3, refusals="route=3,direct=1,route.bond=3"),
              FLIP.format(t=285.361239, flips=5030, copies=5, forced=5, refusals="route=5,direct=1,route.bond=5")],
    "all-copy": [FLIP.format(t=144.851589, flips=0, copies=1255, forced=1159, refusals="off=1159,shadow=7"),
                 FLIP.format(t=254.896785, flips=0, copies=1863, forced=1767, refusals="off=1767,shadow=47")],
}
RTC = ("2026-12-09 06:42:40.123 Df kernel.development[0:1e] (PianoPower) PianoPower: [0s] rtc: 1341543 (2026-12-08 22:16:20 UTC, "
       "offset 1795426637 from the SDAM cell), enabled 1")
RTC_WRONG = RTC + ("\n2026-12-09 06:42:40.456 Df kernel.development[0:1e] (PianoPower) PianoPower: [0s] rtc: the clock "
                   "(2026-12-08 01:24:26 UTC) is not count 1341543 + the SDAM cell 1795426637: cell -> 1795351523, reads back "
                   "1795351523 (status 0x1; 1 stored this boot)\n"
                   "2026-12-09 06:43:10.789 Df kernel.development[0:1e] (PianoPower) PianoPower: [30s] rtc: the clock "
                   "(2026-12-08 22:16:49 UTC) is not count 1341573 + the SDAM cell 1795351523: cell -> 1795426636, reads back "
                   "1795426636 (status 0x1; 2 stored this boot)")
LOG = 'Filtering the log data using "eventMessage CONTAINS"\nTimestamp                  Thread     PID    Type    Activity\n'
SMMU = ("2026-11-16 23:53:54.793 Df kernel.development[0:304] (PianoDpu) PianoDpu: smmu: translation on in place: sctlr 00000061 "
        "tcr 00800020 tcr2 00038061 ttbr0 000000097152c000 mair0 00000044; fsr 0 for 50000 us of the display's own fetches")
SMMU_OFF = ("2026-12-09 05:45:01.002 Df kernel.development[0:3] (PianoDpu) PianoDpu: smmu: not taken: the DRAM top was not probed "
            "(route bank-off)\n2026-12-09 05:45:01.003 Df kernel.development[0:3] (PianoDpu) PianoDpu: B1b off for the boot: the SMMU "
            "bank was not taken\n2026-12-09 05:45:01.004 Df kernel.development[0:3] (PianoDpu) PianoDpu: FAILED at stage 7: B1b zero-copy route")
AERIAL = ("2026-12-08 09:24:36.646 Df kernel.development[0:c1e] (PianoVideo) PianoVideoVT row66 sync-completion: dsta pid 527 name "
          "WallpaperAerials native session 1446379521 codec 68766331 async-flag-cleared 1 pipeline 0 dfrm-reply-after-Demt-ACK 1 "
          "hardware-decode 1")
BESIDE = ("2026-12-08 09:24:40.001 Df kernel.development[0:c1e] (PianoVideo) PianoVideoVT row66 v4: +dec pid {pid} admitted beside "
          "a live decoder (live 2, client limit 16, native limit 16): both decode in hardware, each closes alone")
# The four-view arena line used by the host regression rule.
ARENA = ("2026-12-09 10:01:02.003 Df kernel.development[0:1e] (PianoVideo) PianoVideo: session arena allocated bytes 717225984 "
         "pages 175104 pa-runs 175104 alloc-us 183442 kernel-va-bytes 14155776 views 4")
ARENA_REFUSED = ("2026-12-09 10:01:02.003 Df kernel.development[0:1e] (PianoVideo) PianoVideo: session arena allocated bytes "
                 "717225984 pages 175104 pa-runs 175104 alloc-us 183442\n"
                 "2026-12-09 10:01:03.500 Df kernel.development[0:1e] (PianoVideo) PianoVideo: session arena allocation refused "
                 "bytes 717225984")
VBRING = ("2026-12-09 23:28:26.388 Df kernel.development[0:b7e] (PianoVideo) PianoVideo: V5 native reserve result 0 session "
          "56360001 firmware-open 0\n2026-12-09 23:28:26.388 Df kernel.development[0:b7e] (PianoVideo) PianoVideo: V9g native open "
          "session 56360001 uptime-us 13305961")
VBRING_QUARANTINE = VBRING + ("\n2026-12-09 23:28:26.560 Df kernel.development[0:b7e] (PianoVideo) PianoVideo: V3: the SMMU bank "
                              "could not be set up at step 41: retaining native backing, watchdog 0 fault-bits 00000000\n"
                              "2026-12-09 23:28:26.561 Df kernel.development[0:b7e] (PianoVideo) PianoVideo: V9c quarantine reason -17 "
                              "watchdog 0 fault 00000000 dma-held 1 power-held 0 no-cleanup-MMIO 1 reboot-required 1")
VT = ("park-ms 500 created 30 refused-client-busy 0 refused-other 0 started 0 declined-envelope 8 rejected-format 0 native-busy 0 "
      "prepare-failed 0 closed 0 parked 0 parked-frames 0 retired 0 frames-in 0 frames-out 0 {errors} last-refused pid 0 idle-ms 0 "
      "pending 0 last-declined 3840x2160 last-native-busy pid 0 rc 0 au-cap 4194304 largest-au 0")
DIRECT = "mode 0 wide {wide} sessions 0 direct 0 copied 0 no-destination 0 installs 0 reuses 0"
CPU = ("cpu{i} state wfi entries 145{i}967 residency 23.1%, state ret entries {ret} residency 22.9% "
       "(denied 0, rejected 0, last error 0, in system sleep {slept}{awake})")


def cpuidle(ret=(0, 0, 0, 0, 0, 0, 2051, 1327), slept=0, prime=1, others=0, mode="OS-initiated"):
    """machdep.piano_cpuidle: RET entries per CPU outside system sleep, SLEPT more of each in it (k27 0228: cpu0-5 use it there only)."""
    return "\n".join([CPUIDLE.format(prime=prime, others=others, mode=mode),
                      *(CPU.format(i=i, ret=n + slept, slept=slept, awake="" if i > 5 else ", awake WFI only") for i, n in enumerate(ret))])


CPUIDLE = "level 1 of 1 (prime cores {prime}, others {others}), {mode} mode, latency limit 44 us; psci version 0x10001, CPU_SUSPEND features 3"
SLEEP = ("on; state 1, poll 100 ms, wake mask 0x13, max 0 s; suspends {suspends} (aborted 0), last {last} ms by {who}, "
         "total {last} ms; wakes: power-key 0 lid 0 usb 0 volume-down 0 timer 0 irq 0 keyboard 0 cancelled 0 rtc 1")
# The NPU state sysctls as D1's pad1 boot printed them (2026-12-16, the libdir set staged): the row's passing form.
FASTRPC_UP = "piano-fastrpc version=1 enabled=1 stage=8 (serving) error=0 up=1 retries=0"
CDSP_UP = ("piano-cdsp version=1 enabled=1 stage=20 (handover (proxy votes off)) error=0 up=1 "
           "bringing_up=0 handed_over=1 stops=0")
# The parked form the NPU row guards: a shell still missing at stage 4 keeps the worker down (up=0) until a client's open.
FASTRPC_PARKED = "piano-fastrpc version=1 enabled=1 stage=-4 (unsigned PD shell) error=2 up=0 retries=0"

# ---- the menu-join row (ledger 18): the code's format, since no boot has printed the accepted line yet (review P1-1,
# ---- 2026-12-09). `log show --style compact` lines as the installed systems print kernel lines; then what the row's command
# ---- makes of them (tests below run the command itself on this host with stubs for log, sysctl, route and ping).
JOIN_STAMP = "2026-12-09 06:42:{:06.3f} Df kernel.development[0:1e] (PianoWifi) "
JOIN_LOG = ('Filtering the log data using "eventMessage CONTAINS"\n'
            "Timestamp                  Thread     PID    Type    Activity\n")
ACCEPT_SAE = ("PianoWifi80211: en0: ASSOCIATE accepted: layout 656; h08 00000001 h0c 00001000; upper auth WPA3_SAE; "
              "credential length 13 cipher 10; profile WPA3-SAE")
ACCEPT_WPA2 = ("PianoWifi80211: en0: ASSOCIATE accepted: layout 656; h08 00000001 h0c 00000008; upper auth WPA2_PSK; "
               "credential length 13 cipher 10; profile WPA2-PSK")
ACCEPT_FT_SAE = ACCEPT_SAE.replace("00001000", "00002000").replace("WPA3_SAE", "FT_SAE")
REFUSED_8021X = ("PianoWifi80211: en0: ASSOCIATE refused: authentication selector/flags are inconsistent (layout 656; "
                 "h00 00000000 h04 00000000 h08 00000001 h0c 00000040; credential length 8 cipher 10; no profile kept; "
                 "upper auth 8021X)")
PROFILE_SAE = ("PianoWifiMenuJoinProfile: menu join profile set (generation 3): a network name of 9 byte(s), WPA3-SAE with a "
               "passphrase, the access point not given (none of it is logged)")
PROFILE_WPA2 = ("PianoWifiMenuJoinProfile: menu join profile set (generation 2): a network name of 9 byte(s), WPA2-PSK with a "
                "passphrase, the access point not given (none of it is logged)")
SAE_STATE = ("sae=1 state=0 commits_tx=1 confirms_tx=1 commits_rx=1 confirms_rx=1 refused=0 dropped=0 timeouts=0 "
             "igtk_installed=1 igtk_refused=0 joins={joins} verified={verified} confirm_mismatch=0 h2e_commits=1")
SAE_VERIFIED, SAE_IDLE, SAE_UNVERIFIED = (SAE_STATE.format(joins=1, verified=1), SAE_STATE.format(joins=0, verified=0),
                                          SAE_STATE.format(joins=1, verified=0))
ROUTE = ("   route to: default\ndestination: default\n       mask: default\n    gateway: example-gateway\n"
         "  interface: en0\n      flags: <UP,GATEWAY,DONE,STATIC,PRCLONING,GLOBAL>\n")
PING = ("64 bytes from example-gateway: icmp_seq=600 ttl=64 time=3.9 ms\n--- example-gateway ping statistics ---\n"
        "600 packets transmitted, 600 packets received, 0.0% packet loss\n"
        "round-trip min/avg/max/stddev = 2.1/4.5/9.1/1.2 ms\n")


def stamped(*texts):
    return "".join(JOIN_STAMP.format((index + 1) * 7.1251) + text + "\n" for index, text in enumerate(texts))


LOG_SAE = JOIN_LOG + stamped(REFUSED_8021X, ACCEPT_SAE, PROFILE_SAE)   # a refusal, then the WPA3 join of a later menu join
LOG_WPA2 = JOIN_LOG + stamped(ACCEPT_WPA2, PROFILE_WPA2)
LOG_FALLBACK = JOIN_LOG + stamped(ACCEPT_SAE, PROFILE_SAE, ACCEPT_WPA2, PROFILE_WPA2)   # SAE accepted, then WPA2
MENU_WPA2 = ("menu-join iface=en0 h0c=0x00000008 upper=WPA2_PSK profile=WPA2-PSK\n"
             "sae-lane joins=0 verified=0 sae-accepted=0\n"
             "join-soak 600 sent, 600 received, 0.0% loss\n"
             "menu-profile WPA2-PSK generation=2\n"
             "default-route interface=en0 gateway=yes\n")
MENU_SAE = ("menu-join iface=en0 h0c=0x00001000 upper=WPA3_SAE profile=WPA3-SAE\n"
            "sae-lane joins=1 verified=1 sae-accepted=1\n"
            "join-soak 600 sent, 600 received, 0.0% loss\n"
            "menu-profile WPA3-SAE generation=3\n"
            "default-route interface=en0 gateway=yes\n" + REFUSED_8021X + "\n")
MENU_NONE = ("menu-join none this boot\n"   # no SET 20 reached the front end this boot, and no link either
             "sae-lane joins=0 verified=0 sae-accepted=0\n"
             "join-soak none: no default gateway\n"
             "default-route interface=none gateway=none\n")


def menu_join(log, sae=SAE_VERIFIED, route=ROUTE, ping=PING):
    """The menu-join row's command run on this host: the tablet's log, sysctl, route and ping answer from files, so nothing
    is read from this Mac's log or network and nothing is pinged. Returns the command's output."""
    root = Path(tempfile.mkdtemp(prefix="regress-join-"))
    command = JOIN_ROW.command
    for tool, answer in (("/usr/bin/log", log), ("/usr/sbin/sysctl", sae), ("/sbin/route", route), ("/sbin/ping", ping)):
        data = root / tool.strip("/").replace("/", "-")
        data.write_text(answer)
        stub = root / (tool.strip("/").replace("/", "-") + ".sh")
        stub.write_text("#!/bin/sh\n/bin/cat " + shlex.quote(str(data)) + "\n")
        stub.chmod(0o700)
        assert tool + " " in command, tool
        command = command.replace(tool + " ", shlex.quote(str(stub)) + " ")
    assert not any(tool + " " in command for tool in ("/usr/bin/log", "/usr/sbin/sysctl", "/sbin/route", "/sbin/ping"))
    result = subprocess.run(["/bin/sh", "-c", command], capture_output=True, text=True, timeout=120)
    shutil.rmtree(root, ignore_errors=True)
    assert (result.returncode, result.stderr) == (0, ""), (result.returncode, result.stderr, result.stdout)
    return result.stdout


def probe(boot="{ago:3600}", now="{host_now}", suspends=0, aerial="running", dpu="display=on content_frames=30 ",
          idle="500000000000", asked=0):
    """The need read of a boot an hour up, its panel lit with content flowing."""
    return (f"uuid=6E074656-5B57-37ED-8892-1C08960E047B\nsession={SESSION}\nboot={boot}\nnow={now}\ndpu={dpu}\n"
            f"idle={idle}\nsuspends={suspends}\nvp09=vp09-asked {asked}\naerial={aerial}\n")


SESSION = "1E5EF534-9DC9-4FB2-B031-0D2C79DB7F60"
OTHER = "00000000-0000-4000-8000-000000000001"
# piano-pmset-defaults' state file (both sources held by the owner's own timers: pads 12-09) and a logger line of the script
PMSET_SKIPPED = ("battery skipped the owner's Battery Power timers were there first\n"
                 "ac skipped the owner's AC Power timers were there first\nprefs 0f0f\n")
PMSET_APPLIED = ("battery applied sleep 5 displaysleep 5 hibernatemode 0 powernap 0 tcpkeepalive 0 left standby\n"
                 "ac applied sleep 0 displaysleep 15\nprefs 0f0f\n")
PMSET_SET_BATTERY = ("Timestamp               Ty Process[PID:TID]\n"
                     "2026-12-09 11:40:02.118 Df logger[412:1f03] Battery Power: set displaysleep 5\n")
# launchctl print-disabled (system, then gui/<uid>) as the build Mac prints the tables: a blank line, the header,
# quoted labels. An R1 label that is back reads enabled (or has no line); one the helper still lists reads disabled.
DISABLED = ('\n\tdisabled services = {\n\t\t"com.apple.prngseedd" => disabled\n\t\t"com.apple.fairplayd" => disabled\n'
            '\t\t"com.apple.usbctelemetryd" => enabled\n\t}\n'
            '\n\tdisabled services = {\n\t\t"com.apple.mediaanalysisd" => disabled\n'
            '\t\t"com.apple.pluginkit.pkreporter" => enabled\n\t}\n')
DISABLED_OFF = DISABLED.replace('"com.apple.usbctelemetryd" => enabled', '"com.apple.usbctelemetryd" => disabled')
# boot-quiet-r2-appdirectory-enabled reads the gui table alone, through grep: the header and the label's line (pad1,
# 2026-12-19). The 12-09 helper that two installs carried leaves the label disabled and the Apps grid empty.
R2_KEY = '"com\\.apple\\.duetexpertd"'
R2_ENABLED = '\tdisabled services = {\n\t\t"com.apple.duetexpertd" => enabled\n'
R2_DISABLED = R2_ENABLED.replace("=> enabled", "=> disabled")
ICON_KEY = "piano-iconcache-sync --status"
ICON_SHA = "5f2b9c1d" * 8
ICON_RECORDED = f"piano-iconcache-sync: driver={ICON_SHA} recorded={ICON_SHA} kill_switch=off\n"
ICON_NEVER_RAN = f"piano-iconcache-sync: driver={ICON_SHA} recorded=none kill_switch=off\n"

# The startup row (2026-12-26): both helpers and the recovery shell from the App-cryptex view, nothing of ours in /Library or in BTM.
STARTUP_ROOT = "/System/Volumes/Preboot/Cryptexes/App/System/Library"
STARTUP_HELPERS = f"""job com.unixnu.piano-system {STARTUP_ROOT}/LaunchDaemons/com.unixnu.piano-system.plist
job com.unixnu.pianousb-shell {STARTUP_ROOT}/LaunchDaemons/com.unixnu.pianousb-shell.plist
job com.unixnu.piano-session {STARTUP_ROOT}/LaunchAgents/com.unixnu.piano-session.plist
task system com.unixnu.piano-boot-settime absent
task system com.unixnu.piano-wifi-supplicant on
task aqua com.unixnu.piano-rotated off
child /usr/local/libexec/piano-power-settings --run
child /bin/sh /usr/local/libexec/piano-policy-agent
btm com.unixnu.piano-monitor app enabled
btm-records 41
"""
STARTUP_SUPERVISED = """job com.unixnu.piano-system 
job com.unixnu.pianousb-shell /Library/LaunchDaemons/com.unixnu.pianousb-shell.plist
job com.unixnu.piano-session 
library /Library/LaunchDaemons/com.unixnu.piano-system-support.plist
btm com.unixnu.piano-system-support daemon enabled
btm-records 52
"""

HEALTHY = [
    ["uuid=$(", probe(), 0, 0, None],
    ["hw.activecpu hw.ncpu", "8\n8", 0, 0, None],
    ["machdep.piano_cpuidle", cpuidle() + "\nrpmh aosd 0 entries 0.000 s", 0, 0, None],
    ['] rtc: "', RTC, 0, 0, None],
    ["kern.boottime; /bin/date +%s", "{ sec = {ago:3600}, usec = 621429 } Tue Dec  9 06:46:40 2026\n{host_now}", 0, 0, None],
    ["piano-backlight-lit", "display=on\n" + '    | | |   "piano-backlight-lit" = Yes', 0, 0, None],
    ["piano-backlight-(ambient-valid", '"piano-backlight-ambient-valid" = Yes\n"piano-backlight-auto-active" = Yes\n'
     '"piano-backlight-auto-fault" = No\n', 0, 0, None],
    ["flip mode:", "\n".join(FLIPS["fixed"]), 0, 0, None],
    ["smmu: translation on in place", LOG + SMMU, 0, 0, None],
    ["machdep.piano_gpu_state", "smmu_faults=0 recover_events=0 pf_recovers=0 pf_charged_single=0 faults_terminated=0 recoveries=0 lost_events=0\nws_runs=1", 0, 0, None],
    ["has not completed the NTB IN", LOG + "2026-12-09 06:42:41.000 Df kernel.development[0:5] (PianoDwc3) PianoDwc3: net: "
     "the Mac selected the NCM data interface\n", 0, 0, None],
    ["last-error|^mode ", VT.format(errors="errors 0 last-error stage 0 value 0") + "\n" + DIRECT.format(wide=1), 0, 0, None],
    ["machdep.piano_video_direct_state", DIRECT.format(wide=1), 0, 0, None],
    ["row66 sync-completion", LOG + AERIAL, 0, 0, None],
    ["length(a)", "aerial-pids 1 beside-admits 1\n", 0, 0, None],
    ["PianoVideo: session arena ", LOG + ARENA, 0, 0, None],
    ['BEGINSWITH "PianoVideo: V"', LOG + VBRING, 0, 0, None],
    ["-stats pid,mem", "170   1903M\n170   1905M+\n", 0, 0, None],
    ["machdep.piano_sleep", SLEEP.format(suspends=1, last=90091, who="rtc"), 0, 0, None],
    ["console-uid=", "console-uid=501\nfinder=up", 0, 0, None],
    ["codesign --verify --strict", "PianoMonitor: sealed and running in the console session", 0, 0, None],
    ["piano-userland/pmset-defaults", PMSET_SKIPPED, 0, 0, None],
    ["machdep.piano_wifi_ps", "1\n1", 0, 0, None],
    [R2_KEY, R2_ENABLED, 0, 0, None],   # before the R1 entry: its key is part of this command too
    ["print-disabled", DISABLED, 0, 0, None],
    [ICON_KEY, ICON_RECORDED, 0, 0, None],
    # the defaults audit's rows (2026-12-09): no capture of their own; the passing form is the values, then the header alone
    ["skForPassword", "lock ask=0 delay=300\n" + LOG, 0, 0, None],
    ["mdutil -s", "/:\n\tIndexing enabled. \n/System/Volumes/Data:\n\tIndexing disabled.\n" + LOG, 0, 0, None],
    ["ASSOCIATE accepted", MENU_WPA2, 0, 0, None],   # the menu join of this boot took the WPA2 path
    ["libexec/piano-lw-quiet", "lw-quiet=active\nlw-quiet=resumed-at-login", 0, 0, None],
    # the step-3.1 rows (2026-12-10): the PIL span adopted (pad2's fdms-pad2-0411 capture), the stage byte, the PON FIFO snapshot
    ["piano-inherited-dma-why", '    | |   "piano-inherited-dma-why" = <574859310300000003000000000001010000000000000000000000001f000000>', 0, 0, None],
    # pad1's plan under the window-at-/pram rule: window 0x880000000 + 0x37fe00000 = /pram 0xbffe00000, MAIN ends 0xc00000000
    ["piano-memory-plan", "window-end 51537510400\npram 51537510400\nmain-end 51539607552\n", 0, 0, None],
    ["machdep.piano_sdam_survey", "sdam 0x7100 0x40..0xbf: 80 bytes read (hex count)\n40: 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00\n50: 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00\n60: 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00\n70: 00 30 00 00 00 00 00 00 00 00 00 00 00 00 00 00\n80: 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00\n90: 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00\na0: 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00\nb0: 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00\nflag 0x49 = 00 (baseline)\n", 0, 0, None],
    ["pon-history-v1:", LOG + "2026-12-10 05:00:01.000 Df kernel.development[0:5] (PianoPower) PianoPower: pon-history-v1: begin banks=2 sid=0 read-only=1\n2026-12-10 05:00:01.010 Df kernel.development[0:5] (PianoPower) PianoPower: pon-history-v1: entry=00 offset=000 raw=07010000 state=WARM(01) event=07 data=0001 reset-type=WARM\n", 0, 0, None],
    # the NPU row (2026-12-16): D1's pad1 state lines, the libdir set staged, both kexts serving
    ["machdep.piano_fastrpc_state", FASTRPC_UP + "\n" + CDSP_UP, 0, 0, None],
    ["sfltool dumpbtm", STARTUP_HELPERS, 0, 0, None],
]


def swap(entries, key, out, rc=0, sleep=0, times=None):
    """HEALTHY with the entry whose key it is replaced."""
    return [[key, out, rc, sleep, times] if entry[0] == key else entry for entry in entries]


def before(entries, key, entry):
    """HEALTHY with an entry in front of the one whose key it is."""
    out = []
    for item in entries:
        if item[0] == key:
            out.append(entry)
        out.append(item)
    return out


def next_probe(entries, out):
    """HEALTHY whose first need read is used up, so the second one answers every later read (entries with TIMES)."""
    entries = swap(entries, "uuid=$(", probe(), times=1)
    return entries[:1] + [["uuid=$(", out, 0, 0, None]] + entries[1:]


SLEEP_PROBE = "kern.bootsessionuuid) $("
NEED_READ = ("uuid=$(", SLEEP_PROBE)   # the two reads that carry no exit line


class SettleClock:
    """Let the runner's retry delay advance time without waiting on the test host."""

    def __init__(self, now):
        self.now = now
        self.elapsed = 0

    def time(self):
        return self.now + self.elapsed

    def monotonic(self):
        return self.elapsed

    def sleep(self, seconds):
        self.elapsed += seconds


class Rig:
    """run-regress.py against fake_ssh.py: the entries answer the remote commands; a row's answer ends with the exit line
    the tablet's shell would append."""

    def __init__(self):
        self.root = Path(tempfile.mkdtemp(prefix="regress-test-"))
        self.count = 0

    def close(self):
        shutil.rmtree(self.root, ignore_errors=True)

    def write(self, name, text, mode=0o600):
        path = self.root / name
        path.write_text(text)
        path.chmod(mode)
        return path

    def run(self, entries=HEALTHY, *args, checks=CHECKS, pad="pad1", secret=True, extra=None, clock=None):
        self.count += 1   # a run of its own: the entries' TIMES counts and the calls start fresh
        self.calls = self.root / f"calls-{self.count}.jsonl"
        script = [[key, out if key in NEED_READ or rc or "REGRESS-RC=" in out else out + "\nREGRESS-RC=0", rc, sleep, times]
                  for key, out, rc, sleep, times in entries]
        shutil.copyfile(HERE / "fake_ssh.py", self.root / "ssh")
        (self.root / "ssh").chmod(0o700)
        env = {key: value for key, value in os.environ.items() if not key.startswith("PIANO_")}
        env.update(REGRESS_FAKE_SSH=str(self.write("script.json", json.dumps(script))), REGRESS_FAKE_CALLS=str(self.calls),
                   REGRESS_FAKE_LEFT=str(self.root / f"left-{self.count}.json"), REGRESS_SLEEP_WAIT_S="2", REGRESS_SSH_SETTLE_S="0",
                   PAD_INSTALL_SSH=str(self.root / "ssh"), PAD_INSTALL_SSH_KEY=str(self.write("key", "fake identity")),
                   PAD_INSTALL_REPO=str(self.root), PAD_INSTALL_LOCK_DIR=str(self.root),
                   PAD_INSTALL_PAD1_SSH_TARGET="leo@fake-tablet", PAD_INSTALL_PAD2_SSH_TARGET="leo@fake-tablet")
        if secret:
            env["PAD_INSTALL_SUDO_SECRET"] = str(self.write("sudo.secret", CREDENTIAL + "\n"))
        env.update(extra or {})
        self.out = self.root / "out"
        argv = [pad, "--checks", str(checks), "--out", str(self.out), *args]
        if clock is None:
            self.result = subprocess.run([sys.executable, str(HERE.parent / "run-regress.py"), *argv],
                                         env=env, capture_output=True, text=True, timeout=300)
        else:
            stdout, stderr = io.StringIO(), io.StringIO()
            with (mock.patch.dict(os.environ, env, clear=True), mock.patch.object(regress, "time", clock),
                  redirect_stdout(stdout), redirect_stderr(stderr)):
                code = regress.main(argv)
            self.result = subprocess.CompletedProcess(argv, code, stdout.getvalue(), stderr.getvalue())
        self.calls = [json.loads(line) for line in self.calls.read_text().splitlines()] if self.calls.exists() else []
        self.rows = {}
        if (self.out / "regress.tsv").exists():
            self.rows = {parts[0]: (parts[2], parts[4]) for parts in (line.split("\t") for line in
                         (self.out / "regress.tsv").read_text().splitlines()) if not parts[0].startswith(("#", "id"))}
        return self.result

    def failed(self):
        return {name for name, (status, _) in self.rows.items() if status in ("FAIL", "TIMEOUT", "ERROR")}

    def written(self):
        """Every byte the run wrote or printed."""
        text = self.result.stdout + self.result.stderr
        for path in self.out.glob("*"):
            text += path.read_text(errors="replace")
        return text


BROKEN = [  # (key, the installed systems' broken form): every fix read back in the form it must not return to
    ["hw.activecpu hw.ncpu", "1\n8"],
    ["machdep.piano_cpuidle", cpuidle(ret=(999,) * 8)],
    ['] rtc: "', RTC_WRONG],
    ["kern.boottime; /bin/date +%s", "{ sec = {ago:63930}, usec = 621429 } Tue Dec  9 06:46:40 2026\n{ago:60330}"],
    ["piano-backlight-lit", "display=off\n" + '    | | |   "piano-backlight-lit" = Yes'],
    ["piano-backlight-(ambient-valid", '"piano-backlight-ambient-valid" = Yes\n"piano-backlight-auto-active" = No\n'
     '"piano-backlight-auto-fault" = No\n'],
    ["flip mode:", "\n".join(FLIPS["all-copy"])],
    ["smmu: translation on in place", LOG + SMMU_OFF],
    ["machdep.piano_gpu_state", "smmu_faults=3 recover_events=3 pf_recovers=0 pf_charged_single=0 faults_terminated=0 recoveries=2 lost_events=1\nws_runs=2"],
    ["has not completed the NTB IN", LOG + "PianoDwc3: net: the Mac selected the NCM data interface\nPianoDwc3: net: the host "
     "has not completed the NTB IN armed 2 s ago on a live link: ended so that TX goes on (1 so far)\n"],
    ["machdep.piano_video_direct_state", DIRECT.format(wide=0)],
    ["length(a)", "aerial-pids 0 beside-admits 0\n"],
    ["PianoVideo: session arena ", LOG + ARENA_REFUSED],
    ['BEGINSWITH "PianoVideo: V"', LOG + VBRING_QUARANTINE],   # pad2 step-2 KC e09b37ed: the SMMU bank failed, the core quarantined
    ["-stats pid,mem", "170   1903M\n170   1990M+\n"],
    ["console-uid=", "console-uid=0\nfinder=down"],
    ["codesign --verify --strict", "PianoMonitor.app: a sealed resource is missing or invalid"],
    ["piano-userland/pmset-defaults", PMSET_SKIPPED + PMSET_SET_BATTERY],
    ["machdep.piano_wifi_ps", "0\n1"],
    [R2_KEY, R2_DISABLED],
    ["print-disabled", DISABLED_OFF],
    [ICON_KEY, ICON_NEVER_RAN],
    # the defaults audit's rows: the line each removed override printed (from its source)
    ["skForPassword", "lock ask=0 delay=0\n" + LOG + "2026-12-09 05:44:01.100 Df piano-power-settings[801:1a] start: require "
     "password immediately after display sleep for uid 501: askForPassword 0 -> 1, askForPasswordDelay 300 -> 0\n"],
    ["mdutil -s", "/:\n\tIndexing enabled. \n/System/Volumes/Data:\n\tIndexing enabled. \n" + LOG +
     "2026-12-09 05:44:02.000 Df logger[812:2b] volumes: indexing on /System/Volumes/Data (mdutil -i on)\n"
     "2026-12-09 05:47:10.000 Df logger[900:3c] spotlight: indexing paused on /System/Volumes/Data (mdutil -i off)\n"],
    ["libexec/piano-lw-quiet", "lw-quiet=inactive\nlw-quiet=not-resumed-at-login"],
    ["ASSOCIATE accepted", MENU_NONE],   # no SET 20 reached the front end: the join is gone
    ["piano-inherited-dma-why", '    | |   "piano-inherited-dma-why" = <5748593103000000030000000000010100000000000000000000000006000000>'],   # installed step 3 with fd-Guc: pil gate 0x6, mpss n
    ["piano-memory-plan", "window-end 51535413248\npram 51537510400\nmain-end 51539607552\n"],   # the 4 MiB headroom: 2 MiB unmanaged below /pram
    ["machdep.piano_sdam_survey", "sdam 0x7100 0x40..0xbf: 80 bytes read (hex count)\n40: 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00\n50: 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00\n60: 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00\n70: 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00\n80: 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00\n90: 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00\na0: 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00\nb0: 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00\nflag 0x49 = 00 (baseline)\n"],   # an FD without the stage byte: the cell stays 0x00
    ["pon-history-v1:", LOG + "2026-12-10 05:00:01.000 Df kernel.development[0:5] (PianoPower) PianoPower: pon-history-v1: begin banks=2 sid=0 read-only=1\n2026-12-10 05:00:01.001 Df kernel.development[0:5] (PianoPower) PianoPower: pon-history-v1: end valid=0 reason=not-v7\n"],   # the snapshot ran but read nothing
    ["machdep.piano_fastrpc_state", FASTRPC_PARKED + "\n" + CDSP_UP],   # the NPU row's down form: the worker parked at stage 4, up=0
    ["sfltool dumpbtm", STARTUP_SUPERVISED],   # Step 3.6.92k: the supervisor's /Library job and its Login Items row
]


class RunnerTests(unittest.TestCase):
    def startup_row(self, uid="501", paths=STARTUP_ROOT, tasks="", btm="", library=()):
        """The startup row's own shell, wrapped as the runner wraps it, over stand-ins of its tools."""
        with tempfile.TemporaryDirectory() as folder:
            folder = Path(folder)
            tools = {
                "launchctl": f"""case "$2" in
  system/com.unixnu.piano-system) printf '\\tpath = {paths}/LaunchDaemons/%s.plist\\n\\tpid = 77\\n' "${{2##*/}}" ;;
  system/com.unixnu.pianousb-shell) printf '\\tpath = {paths}/LaunchDaemons/%s.plist\\n\\tpid = 78\\n' "${{2##*/}}" ;;
  gui/{uid if int(uid) >= 501 else 0}/com.unixnu.piano-session) printf '\\tpath = {paths}/LaunchAgents/%s.plist\\n' "${{2##*/}}" ;;
  *) exit 113 ;;
esac""",
                "stat": f"echo {uid}",
                "PianoHelper": f"[ \"$1\" = tasks ] && [ \"$2\" -ge 501 ] || exit 64\nprintf 'system com.unixnu.piano-wifi-supplicant on\\n{tasks}'",
                "ps": "printf '    1 /sbin/launchd\\n   77 /usr/local/libexec/piano-power-settings --run\\n'\n"
                      "printf '   77 /bin/sh /usr/local/libexec/piano-policy-agent\\n   78 /bin/sh\\n'",
                "sfltool": "printf ' #1:\\n   Type: app (0x2)\\n   Disposition: [enabled, allowed, notified] (0xb)\\n"
                           "   Identifier: 2.com.unixnu.piano-monitor\\n'\n" + (f"printf '{btm}'" if btm else ""),
            }
            script = STARTUP_ROW.command.removeprefix("sudo ") + f'; echo "{regress.ANCHOR}$?"'
            for name, body in tools.items():
                (folder / name).write_text("#!/bin/sh\n" + body + "\n")
                (folder / name).chmod(0o755)
                script = re.sub(rf"/(?:usr/)?(?:bin|local/libexec)/{name}\b", str(folder / name), script)
            (folder / "root/Users").mkdir(parents=True)
            for name in library:
                (folder / "root" / name).parent.mkdir(parents=True, exist_ok=True)
                (folder / "root" / name).touch()
            script = script.replace(" /Library/", f" {folder}/root/Library/").replace("cd /Users ", f"cd {folder}/root/Users ")
            run = subprocess.run(["/bin/sh", "-c", script], capture_output=True, text=True, timeout=30)
        self.assertEqual(run.stderr, "")
        self.assertRegex(run.stdout, rf"{regress.ANCHOR}0\n\Z")
        return regress.grade(STARTUP_ROW, run.stdout, 0)

    def test_startup_row_passes_on_the_two_helpers(self):
        for root in (STARTUP_ROOT, "/System/Cryptexes/App/System/Library"):
            self.assertEqual(self.startup_row(paths=root)[0], "PASS")
        self.assertEqual(self.startup_row(uid="88")[0], "PASS")   # the login window: the helper of gui/0
        self.assertEqual(self.startup_row(tasks="aqua com.unixnu.piano-rotated off\\n")[0], "PASS")
        blocked = " #2:\\n   Type: agent (0x8)\\n   Disposition: [disabled, allowed] (0x2)\\n   URL: Contents/Library/LaunchAgents/com.unixnu.piano-osk-watch.plist\\n"
        self.assertEqual(self.startup_row(btm=blocked)[0], "PASS")

    def test_startup_row_fails_on_each_shape_of_the_earlier_layouts(self):
        seed = " #2:\\n   Type: legacy daemon (0x10010)\\n   Disposition: [enabled, allowed] (0x3)\\n   Identifier: 16.org.droidvm.run.0\\n"
        for case, want in (({"paths": "/Library"}, "no line matches"),
                           ({"library": ("Library/LaunchAgents/com.unixnu.piano-camera-default.plist",)}, "library "),
                           ({"library": ("Library/LaunchDaemons/org.droidvm.run.0.plist",)}, "library "),
                           ({"library": ("Users/x/Library/LaunchAgents/com.unixnu.piano-osk-watch.plist",)}, "library "),
                           ({"btm": seed}, "btm org.droidvm.run.0 daemon enabled"),
                           ({"tasks": "system com.unixnu.piano-policy-agent absent\\n"}, "absent"),
                           ({"tasks": "system com.unixnu.piano-lw-quiet earlier-definition\\n"}, "earlier-definition")):
            with self.subTest(case=case):
                status, detail = self.startup_row(**case)
                self.assertEqual(status, "FAIL")
                self.assertIn(want, detail)

    def test_a_command_that_ends_with_a_semicolon_is_refused(self):
        # The runner appends "; echo ...": the row of 2026-12-24 ended with ";" and its shell answered with a syntax error (exit 2).
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "checks.tsv"
            path.write_text("a-row\tnew\techo a;\tre ^a\ta\t\tyes\tUNVERIFIED\n")
            with self.assertRaisesRegex(regress.ConfigError, "ends with"):
                regress.load_checks(path)

    def setUp(self):
        self.rig = Rig()
        self.addCleanup(self.rig.close)

    def test_a_healthy_boot_passes_and_skips_only_what_this_boot_cannot_show(self):
        result = self.rig.run()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("RESULT PASS (PASS=35 FAIL=0 SKIP=2 TIMEOUT=0 ERROR=0; 4 attended rows not run", result.stdout)
        self.assertEqual({name for name, (status, _) in self.rig.rows.items() if status == "SKIP"},
                         {"vp9-first-psc-no-quarantine", "sleep-no-selfwake"})
        self.assertEqual(self.rig.rows["boot-same"], ("PASS", "the same boot session answered at the end"))
        self.assertIn("# uuid=6E074656-5B57-37ED-8892-1C08960E047B", (self.rig.out / "regress.tsv").read_text())

    def test_video_arena_known_positive_uses_the_rebuilt_kc_view_count(self):
        check = next(row for row in regress.load_checks(CHECKS) if row.id == "video-arena-kva")
        self.assertIn("kernel-va-bytes 14155776 views 4", check.known_positive)
        self.assertEqual(regress.grade(check, ARENA, 0)[0], "PASS")
        self.assertEqual(regress.grade(check, ARENA.replace("views 4", "views 2"), 0)[0], "FAIL")
        # A fresh idle cold boot has no session arena line: nothing to count, SKIP on either pad.
        self.assertEqual(regress.grade(check, LOG, 0)[0], "SKIP")
        self.assertEqual(regress.grade(check, ARENA_REFUSED, 0)[0], "FAIL")
        self.assertEqual(regress.grade(check, ARENA_REFUSED.splitlines()[-1], 0)[0], "FAIL")

    def test_an_idle_boot_with_no_aerial_session_skips_the_arena_row(self):
        for pad in ("pad1", "pad2"):
            with self.subTest(pad=pad):
                rig = Rig()
                self.addCleanup(rig.close)
                result = rig.run(swap(HEALTHY, "PianoVideo: session arena ", LOG), pad=pad)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertEqual(rig.rows["video-arena-kva"][0], "SKIP")

    def test_every_fix_read_back_in_its_broken_form_fails(self):
        entries = HEALTHY
        for key, out in BROKEN:
            entries = swap(entries, key, out)
        result = self.rig.run(entries)
        self.assertEqual(result.returncode, 1)
        self.assertEqual(self.rig.failed(), {"cpus-8-online", "cpuidle-8-cpus-idle", "clock-boot-calendar", "clock-wall-after-sync",
                                            "display-state-consistent", "backlight-auto", "flips-over-copies-while-lit",
                                            "smmu-translation-on", "gpu-smmu-faults-recover-events-this-boot",
                                            "ncm-no-ntb-in-timeouts", "video-core-not-quarantined",
                                            "aerial-one-session", "video-arena-kva", "video-bring-up-no-quarantine", "ws-mem-flat-idle",
                                            "hid-login-console-session", "piano-monitor-desktop",
                                            "pmset-defaults-no-override", "wifi-ps-sae-defaults", "boot-quiet-r1-not-disabled",
                                            "boot-quiet-r2-appdirectory-enabled", "iconcache-sync-driver-recorded",
                                            "lock-screen-setting-untouched", "spotlight-flags-not-rewritten",
                                            "lw-quiet-active-resumed-at-login", "wifi-menu-join-600-ping",
                                            "memplan-pil-gate-adopted", "memplan-top-headroom-2mib", "prexnu-stage-byte-handoff",
                                            "pon-history-snapshot", "npu-cdsp-fastrpc-serving",
                                            "startup-two-helpers-no-login-items"})
        self.assertEqual(self.rig.rows["clock-rtc-cell-at-boot"][0], "PASS")   # row 19 holds while row 24's line is there
        self.assertEqual(self.rig.rows["aerial-hw-decode"][0], "PASS")
        self.assertIn("RESULT FAIL (PASS=3 FAIL=32 SKIP=2", result.stdout)
        self.assertIn("menu-join none this boot", self.rig.rows["wifi-menu-join-600-ping"][1])
        self.assertIn("is not count", self.rig.rows["clock-boot-calendar"][1])
        self.assertIn("no line matches 'PianoDpu: smmu: translation on in place", self.rig.rows["smmu-translation-on"][1])
        self.assertIn("has not completed the NTB IN", self.rig.rows["ncm-no-ntb-in-timeouts"][1])
        self.assertIn("f1=0, c1=1255, f2=0, c2=1863", self.rig.rows["flips-over-copies-while-lit"][1])
        self.assertIn("'n >= 1' is false", self.rig.rows["video-arena-kva"][1])
        self.assertIn("V9c quarantine", self.rig.rows["video-bring-up-no-quarantine"][1])   # no arena line carries its kernel VA
        self.assertIn("a line the fix must remove: 'askForPassword'", self.rig.rows["lock-screen-setting-untouched"][1])
        self.assertIn("a line the fix must remove: 'mdutil -i on'", self.rig.rows["spotlight-flags-not-rewritten"][1])
        self.assertIn("lw-quiet=active", self.rig.rows["lw-quiet-active-resumed-at-login"][1])

    def test_the_rows_a_need_holds_back_run_once_the_boot_shows_it(self):
        # At 45 s the late clock row still skips. The VP9 error and short keyboard wake are judged.
        entries = swap(HEALTHY, "uuid=$(", probe(boot="{ago:45}", suspends=1, asked=3))
        entries = swap(entries, "last-error|^mode ", VT.format(errors="errors 1 last-error stage 70 value -19") + "\n" + DIRECT.format(wide=1))
        entries = swap(entries, "machdep.piano_sleep", SLEEP.format(suspends=1, last=0, who="keyboard"))
        self.assertEqual(self.rig.run(entries).returncode, 1)
        self.assertEqual(self.rig.failed(), {"vp9-first-psc-no-quarantine", "sleep-no-selfwake"})
        self.assertEqual({name for name, (status, _) in self.rig.rows.items() if status == "SKIP"},
                         {"video-core-not-quarantined", "video-bring-up-no-quarantine", "backlight-auto",
                          "clock-wall-after-sync", "npu-cdsp-fastrpc-serving"})   # bound to a later uptime
        self.assertIn("value=-19", self.rig.rows["vp9-first-psc-no-quarantine"][1])
        self.assertIn("who='keyboard'", self.rig.rows["sleep-no-selfwake"][1])
        # the same uptime, every fix in place: the rows it held back pass
        entries = swap(HEALTHY, "uuid=$(", probe(boot="{ago:45}", suspends=1, asked=1))
        result = self.rig.run(entries)
        self.assertEqual((result.returncode, self.rig.failed()), (0, set()), result.stdout)

    def test_a_dark_panel_and_a_missing_link_skip_instead_of_judging(self):
        entries = swap(HEALTHY, "uuid=$(", probe(dpu="display=off content_frames=0 "))
        entries = swap(entries, "piano-backlight-lit", "display=off\n" + '    | | |   "piano-backlight-lit" = No')
        entries = swap(entries, "has not completed the NTB IN", LOG)   # no NCM link this boot: nothing to count
        result = self.rig.run(entries)
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual({name for name, (status, _) in self.rig.rows.items() if status == "SKIP"},
                         {"flips-over-copies-while-lit", "backlight-auto", "ncm-no-ntb-in-timeouts",
                          "vp9-first-psc-no-quarantine", "sleep-no-selfwake"})
        lit = swap(entries, "piano-backlight-lit", "display=off\n" + '    | | |   "piano-backlight-lit" = Yes')   # pad2's row 22
        self.assertEqual(self.rig.run(lit).returncode, 1)
        self.assertEqual(self.rig.failed(), {"display-state-consistent"})

    def test_an_unknown_oid_a_lost_ssh_and_a_refused_sudo_never_pass(self):
        # the tablet's shell answers, and its command failed: graded on what it printed
        entries = swap(HEALTHY, "machdep.piano_video_direct_state",
                       "sysctl: unknown oid 'machdep.piano_video_direct_state'\nREGRESS-RC=1")
        entries = swap(entries, "piano-userland/pmset-defaults", PMSET_SKIPPED + "REGRESS-RC=2")   # matching text, a failing command
        entries = swap(entries, "machdep.piano_wifi_ps", "ssh: connect to host: No route to host", rc=255)
        entries = swap(entries, "flip mode:", "sudo: 1 incorrect password attempt", rc=1)
        result = self.rig.run(entries)
        self.assertEqual(result.returncode, 1)
        status, detail = self.rig.rows["video-core-not-quarantined"]
        self.assertEqual(status, "FAIL")
        self.assertIn("does not match", detail)
        self.assertIn("unknown oid 'machdep.piano_video_direct_state'", detail)
        self.assertEqual(self.rig.rows["pmset-defaults-no-override"][0], "FAIL")
        self.assertIn("the command exited 2", self.rig.rows["pmset-defaults-no-override"][1])
        self.assertEqual(self.rig.rows["wifi-ps-sae-defaults"],
                         ("ERROR", "ssh exit 255 (3 tries): ssh: connect to host: No route to host"))
        self.assertIn("the remote shell did not report (exit 1): 'sudo: 1 incorrect password attempt'",
                      self.rig.rows["flips-over-copies-while-lit"][1])
        self.assertEqual(self.rig.run(swap(HEALTHY, "uuid=$(", "ssh_exchange_identification: Connection closed", rc=255)).returncode, 2)

    def test_a_banner_timeout_is_tried_again_and_the_row_is_judged_on_its_answer(self):
        # 12-15, both pads after the first disk boot: "Connection timed out during banner exchange" (255) and "No SSH
        # destination ready" (69) on one read, the same row answering on the next
        banner = "Connection to fe80::1%en8 port 22: Connection timed out during banner exchange"
        entries = before(HEALTHY, "machdep.piano_wifi_ps", ["machdep.piano_wifi_ps", banner, 255, 0, 1])
        entries = before(entries, "flip mode:", ["flip mode:", "No SSH destination ready for pad1", 69, 0, 1])
        entries = before(entries, "uuid=$(", ["uuid=$(", banner, 255, 0, 1])
        result = self.rig.run(entries)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.rig.rows["wifi-ps-sae-defaults"][0], "PASS")
        self.assertNotIn("ERROR", {status for status, _ in self.rig.rows.values()})
        for what in ("need read", "wifi-ps-sae-defaults", "flips-over-copies-while-lit"):
            self.assertIn(f"ssh-retry {what}: answered on try 2", result.stdout)
        self.assertEqual(sum("machdep.piano_wifi_ps" in call["command"] for call in self.rig.calls), 2)

    def test_a_completed_row_is_graded_even_when_ssh_resets_after_its_exit_line(self):
        key = "machdep.piano_wifi_ps"
        reset = "ssh: read from remote host: Connection reset by peer"
        for answer, expected in (("0\n1\nREGRESS-RC=2", "FAIL"), ("1\n1\nREGRESS-RC=0", "PASS")):
            with self.subTest(expected=expected):
                entries = before(HEALTHY, key, [key, f"{answer}\n{reset}\n", 255, 0, 1])
                result = self.rig.run(entries, "--only", "wifi-ps-sae-defaults")
                self.assertEqual(sum(key in call["command"] for call in self.rig.calls), 1)
                self.assertEqual(self.rig.rows["wifi-ps-sae-defaults"][0], expected)
                self.assertEqual(result.returncode, int(expected == "FAIL"))
                self.assertNotIn("ssh-retry", result.stdout)

    def test_clock_retry_is_graded_against_the_host_time_of_its_own_attempt(self):
        key = "kern.boottime; /bin/date +%s"
        now = 1_800_000_000
        clock = SettleClock(now)
        sample = f"{{ sec = {now - 3600}, usec = 0 }}\n{now + 15 - 310}"
        entries = swap(HEALTHY, key, sample)
        entries = before(entries, key, [key, "Connection timed out during banner exchange", 255, 0, 1])
        result = self.rig.run(entries, "--only", "clock-wall-after-sync", clock=clock,
                              extra={"REGRESS_SSH_SETTLE_S": "15"})
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertEqual(self.rig.rows["clock-wall-after-sync"][0], "FAIL")
        self.assertIn(f"host_now={now + 15}", self.rig.rows["clock-wall-after-sync"][1])
        self.assertEqual(clock.elapsed, 15)
        self.assertIn("ssh-retry clock-wall-after-sync: answered on try 2", result.stdout)

    def test_an_answer_is_never_tried_again_and_a_gone_pad_gets_one_try_per_read(self):
        # a failing command (its shell answered) and a sudo refusal are answers, not transport: one call each
        entries = swap(HEALTHY, "flip mode:", "sudo: 1 incorrect password attempt", rc=1)
        result = self.rig.run(entries)
        self.assertEqual(sum("flip mode:" in call["command"] for call in self.rig.calls), 1)
        self.assertNotIn("ssh-retry", result.stdout)
        # the pad gone after the need read: the first row's series fails (3 tries), later rows one try until one answers
        gone = "ssh: connect to host fe80::1%en8 port 22: Operation timed out"
        checks = self.rig.write("checks.tsv", "\n".join(
            f"{name}\t1\t/bin/echo {name}\tre {name}\tknown\t\tyes\tUNVERIFIED\t" for name in ("ra", "rb", "rc")))
        result = self.rig.run([["uuid=$(", probe(), 0, 0, None], ["/bin/echo ra", gone, 255, 0, None],
                               ["/bin/echo rb", gone, 255, 0, None], ["/bin/echo rc", "rc", 0, 0, None]], checks=checks)
        self.assertEqual([sum(f"/bin/echo {name}" in call["command"] for call in self.rig.calls) for name in ("ra", "rb", "rc")],
                         [3, 1, 1], "three tries for the first row, then one try each while nothing answers")
        self.assertEqual((self.rig.rows["ra"][0], self.rig.rows["rb"][0], self.rig.rows["rc"][0]), ("ERROR", "ERROR", "PASS"))
        self.assertIn("ssh exit 255 (3 tries)", self.rig.rows["ra"][1])
        self.assertIn("ssh-retry ra: no answer after 3", result.stdout)
        self.assertIn("ssh-retry rb: no answer after 1", result.stdout)

    def test_a_command_that_does_not_answer_in_time_is_a_timeout(self):
        checks = self.rig.write("checks.tsv", "\n".join([
            "slow\t1\t/bin/sleep 5\tre .\tknown\t\tyes\tUNVERIFIED\ttimeout=1",
            "quick\t1\t/bin/echo up\tre up\tknown\t\tyes\tUNVERIFIED\t"]))
        result = self.rig.run([["uuid=$(", probe(), 0, 0, None], ["/bin/sleep 5", "", 0, 3, None],
                               ["/bin/echo up", "up", 0, 0, None]], checks=checks)
        self.assertEqual(result.returncode, 1)
        self.assertEqual(self.rig.rows["slow"], ("TIMEOUT", "no answer in 1 s"))
        self.assertEqual(self.rig.rows["quick"][0], "PASS")
        self.assertIn("TIMEOUT=1", result.stdout)

    def test_only_runs_the_named_rows_and_the_attended_rows_never_run(self):
        result = self.rig.run(HEALTHY, "--only", "ncm")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual(set(self.rig.rows), {"ncm-no-ntb-in-timeouts", "boot-same"})
        result = self.rig.run(HEALTHY, "--quick")
        self.assertEqual(self.rig.rows["ws-mem-flat-idle"], ("SKIP", "needs: a full run (--quick leaves the slow rows out)"))
        self.assertEqual(self.rig.rows["clock-wall-after-sync"][0], "PASS")
        # an attended row is never run, whatever this boot would let it judge
        rows = [line for line in CHECKS.read_text().splitlines()
                if line.startswith(("cpus-8-online\t", "sleep-key-press-wake\t"))]
        checks = self.rig.write("checks.tsv", "\n".join(rows) + "\n")
        result = self.rig.run(swap(HEALTHY, "uuid=$(", probe(suspends=1)), checks=checks)
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual(set(self.rig.rows), {"cpus-8-online", "boot-same"})
        self.assertIn("1 attended rows not run", result.stdout)

    def test_the_sudo_credential_travels_on_standard_input_only(self):
        self.assertEqual(self.rig.run().returncode, 0)
        root = [call for call in self.rig.calls if call["command"].startswith("/usr/bin/sudo -S -p '' sh -c ")]
        self.assertEqual(len(root), 8)   # includes the GPU faults row's WindowServer service read, the icon cache unit's --status
        # and the startup row's BTM dump
        self.assertTrue(all(call["stdin"] == CREDENTIAL + "\n" for call in root))
        self.assertTrue(any("log show --start" in call["command"] and "kern.boottime" in call["command"]
                            and "flip mode:" in call["command"] for call in root))
        self.assertTrue(any("/private/var/db/piano-userland/pmset-defaults" in call["command"] for call in root))
        self.assertTrue(any("/bin/sh /usr/local/libexec/piano-lw-quiet" in call["command"] for call in root))
        self.assertTrue(any("launchctl print system/com.apple.WindowServer" in call["command"] for call in root))
        self.assertTrue(any("machdep.piano_sdam_survey" in call["command"] for call in root))
        self.assertTrue(any("machdep.piano_fastrpc_state" in call["command"] for call in root))
        self.assertTrue(any("/usr/bin/sfltool dumpbtm" in call["command"] for call in root))
        self.assertTrue(all(call["command"].endswith("echo \"REGRESS-RC=$?\"'") for call in root))
        self.assertTrue(all(call["stdin"] == "" for call in self.rig.calls if call not in root))
        self.assertTrue(all(CREDENTIAL not in call["command"] for call in self.rig.calls))   # never in argv
        self.assertNotIn(CREDENTIAL, self.rig.written())

    def test_without_a_credential_the_root_rows_cannot_run(self):
        result = self.rig.run(secret=False)
        self.assertEqual(result.returncode, 2)
        self.assertIn("STOP:", result.stderr)
        self.assertEqual(self.rig.run(HEALTHY, "--only", "cpus-8-online", secret=False).returncode, 0)
        self.assertEqual(self.rig.run(pad="pad9").returncode, 2)

    def sleeping(self, after, answer):
        """HEALTHY for a --sleep-once run: one need read, the dropped sleep request, then `answer`, then `after`."""
        entries = next_probe(HEALTHY, after)
        entries = before(entries, "machdep.piano_sleep", [SLEEP_PROBE, answer, 0, 0, None])
        return before(entries, SLEEP_PROBE, ["pmset relative wake 90", "", 255, 0, None])

    def test_sleep_once_judges_selfwake_and_needs_the_same_boot(self):
        entries = self.sleeping(probe(suspends=1), f"{SESSION} 1\n")
        result = self.rig.run(entries, "--sleep-once")
        self.assertEqual((result.returncode, self.rig.failed()), (0, set()), result.stdout)
        self.assertEqual(self.rig.rows["sleep-no-selfwake"][0], "PASS")
        self.assertIn("sleep-once: slept and came back in the same boot", result.stdout)
        self.assertTrue(any(call["command"] == "/usr/bin/sudo -S -p '' sh -c " + shlex.quote("pmset relative wake 90 && pmset sleepnow")
                            and call["stdin"] == CREDENTIAL + "\n" for call in self.rig.calls), self.rig.calls)
        # The pad reboots instead of waking. Both the sleep check and the boot check fail.
        result = self.rig.run(self.sleeping(probe().replace(SESSION, OTHER), f"{OTHER} 0\n"), "--sleep-once")
        self.assertEqual(result.returncode, 1)
        self.assertEqual(self.rig.failed(), {"sleep-no-selfwake", "boot-same"})
        self.assertIn("another boot", self.rig.rows["sleep-no-selfwake"][1])
        # a sleep assertion holds the pad: nothing is judged
        result = self.rig.run(self.sleeping(probe(), f"{SESSION} 0\n"), "--sleep-once")
        self.assertEqual((result.returncode, self.rig.failed()), (0, set()), result.stdout)
        self.assertIn("sleep-once: the pad did not suspend within 2 s", result.stdout)
        self.assertEqual(self.rig.rows["sleep-no-selfwake"][0], "SKIP")

    def test_the_boot_must_be_the_same_at_the_end(self):
        result = self.rig.run(next_probe(HEALTHY, probe().replace(SESSION, OTHER)))
        self.assertEqual(result.returncode, 1)
        self.assertEqual(self.rig.failed(), {"boot-same"})


    def test_pmset_defaults_row_judges_no_value_only_an_override(self):
        cases = [(PMSET_SKIPPED, "PASS"),   # the owner's 0/0 left alone
                 (PMSET_APPLIED, "PASS"),   # our values on a pad whose timers were ours
                 (PMSET_APPLIED + PMSET_SET_BATTERY, "PASS"),   # we set a source we own: no override
                 (PMSET_SKIPPED + PMSET_SET_BATTERY, "FAIL"),   # we wrote a source the owner holds
                 ("battery skipped the owner's Battery Power timers were there first\nac applied sleep 0 displaysleep 15\n"
                  "2026-12-09 11:40:02.118 Df logger[412:1f03] AC Power: set displaysleep 15\n", "PASS"),
                 ("cat: /private/var/db/piano-userland/pmset-defaults: No such file or directory\n", "FAIL")]   # never ran
        for out, want in cases:
            self.rig.run(swap(HEALTHY, "piano-userland/pmset-defaults", out))
            self.assertEqual(self.rig.rows["pmset-defaults-no-override"][0], want, out)

    def test_the_r1_row_reads_both_override_tables(self):
        """boot-quiet-r1-not-disabled: the eight R1 labels enabled or absent in both tables; one still disabled, or a
        table that did not answer, never passes."""
        row = "boot-quiet-r1-not-disabled"
        header = "\n\tdisabled services = {\n\t}\n"
        system_only = DISABLED.rsplit("\n\tdisabled services = {", 1)[0]   # the gui table did not answer
        gui_off = DISABLED.replace('"com.apple.pluginkit.pkreporter" => enabled',
                                   '"com.apple.pluginkit.pkreporter" => disabled')
        for out, want, detail in ((DISABLED, "PASS", None),
                                  (header * 2, "PASS", None),   # never overridden: no line at all is not disabled
                                  (DISABLED_OFF, "FAIL", '"com.apple.usbctelemetryd" => disabled'),
                                  (gui_off, "FAIL", '"com.apple.pluginkit.pkreporter" => disabled'),
                                  (system_only, "FAIL", "n=1")):
            self.rig.run(swap(HEALTHY, "print-disabled", out))
            self.assertEqual(self.rig.rows[row][0], want, out)
            if detail:
                self.assertIn(detail, self.rig.rows[row][1])
        reads = [call for call in self.rig.calls if "print-disabled system" in call["command"]]
        self.assertEqual(len(reads), 1)   # the row's one read, as the console user (no credential)
        self.assertEqual(reads[0]["stdin"], "")
        self.assertIn("/bin/launchctl print-disabled system 2>&1; /bin/launchctl print-disabled gui/501 2>&1", reads[0]["command"])

    def test_the_r2_row_fails_while_the_app_directory_host_is_disabled(self):
        """boot-quiet-r2-appdirectory-enabled: the label the policy says it restored reads enabled, or has no line, in
        the gui table; still disabled (the helper of 12-09 on a Step 3.6.75 system), or no table, never passes."""
        row = "boot-quiet-r2-appdirectory-enabled"
        header = "\tdisabled services = {\n"
        for out, want, detail in ((R2_ENABLED, "PASS", None),
                                  (header, "PASS", None),   # never overridden: the plist's own state, which is enabled
                                  (R2_DISABLED, "FAIL", '"com.apple.duetexpertd" => disabled'),
                                  ("Could not find domain for user gui: 501\n", "FAIL", "n=0")):
            self.rig.run(swap(HEALTHY, R2_KEY, out))
            self.assertEqual(self.rig.rows[row][0], want, out)
            if detail:
                self.assertIn(detail, self.rig.rows[row][1])
        reads = [call for call in self.rig.calls if "duetexpertd" in call["command"]]
        self.assertEqual(len(reads), 1)
        self.assertEqual(reads[0]["stdin"], "")   # as the console user: the gui table is the user's own
        check = next(check for check in regress.load_checks(CHECKS) if check.id == row)
        self.assertIn("NSCocoaErrorDomain 4099", check.known_positive)
        self.assertTrue(check.owner_free)

    def test_the_icon_cache_row_fails_until_the_unit_recorded_this_driver(self):
        """iconcache-sync-driver-recorded: the unit's --status names the installed driver's fingerprint as recorded; a
        unit that is not installed, never ran, or recorded another driver fails; its kill switch is the owner's."""
        row = "iconcache-sync-driver-recorded"
        other = ICON_RECORDED.replace(f"recorded={ICON_SHA}", "recorded=" + "0c" * 32)
        for out, rc, want, detail in ((ICON_RECORDED, 0, "PASS", None),
                                      (ICON_NEVER_RAN, 0, "FAIL", "recorded='none'"),
                                      (other, 0, "FAIL", "is false"),
                                      (ICON_RECORDED.replace("driver=" + ICON_SHA, "driver=none").replace(
                                          "recorded=" + ICON_SHA, "recorded=none"), 0, "FAIL", "driver='none'"),
                                      (ICON_NEVER_RAN.replace("kill_switch=off", "kill_switch=on"), 0, "PASS", None),
                                      ("sh: /usr/local/libexec/piano-iconcache-sync: No such file or directory\nREGRESS-RC=127",
                                       0, "FAIL", "does not match")):
            self.rig.run(swap(HEALTHY, ICON_KEY, out, rc))
            self.assertEqual(self.rig.rows[row][0], want, out)
            if detail:
                self.assertIn(detail, self.rig.rows[row][1])

    def test_the_menu_join_row_splits_on_the_h0c_word_and_never_skips(self):
        # Review P1-1 (2026-12-09): a WPA2/WPA3 transition access point is joined by whichever path airportd chose. The row
        # reads the last accepted SET 20's h0c word and judges that path. It has no need and no skip unless: a boot with a
        # join is always judged, and a boot without one FAILs instead of skipping.
        self.assertEqual((JOIN_ROW.needs, [clause.kind for clause in JOIN_ROW.rule]), ([], ["num"] * 4))
        five = PING.replace("600 packets received, 0.0% packet loss", "598 packets received, 0.33% packet loss")
        cases = [  # (the row's output as the command made it on this host, the status, what the detail names)
            (menu_join(LOG_SAE), "PASS", "h0c=0x00001000"),   # the SAE arm: accepted, verified, 600 answered
            (menu_join(LOG_WPA2, sae=SAE_IDLE), "PASS", "h0c=0x00000008"),   # the WPA2 arm
            (menu_join(LOG_SAE, sae=SAE_UNVERIFIED), "FAIL", "verified=0"),   # accepted; the exchange never verified
            (menu_join(LOG_FALLBACK, sae=SAE_IDLE), "FAIL", "accepted=1"),   # SAE accepted, then WPA2: the first never verified
            (menu_join(JOIN_LOG + stamped(ACCEPT_FT_SAE, PROFILE_SAE)), "FAIL", "h0c='0x00002000'"),   # not a word of the gate
            (menu_join(JOIN_LOG + stamped(REFUSED_8021X), sae=SAE_IDLE, route=""), "FAIL", "menu-join none this boot"),
            (menu_join(JOIN_LOG, sae=SAE_IDLE, route=""), "FAIL", "menu-join none this boot"),   # nothing reached SET 20
            (menu_join(LOG_SAE, route=ROUTE.replace("interface: en0", "interface: en5")), "FAIL", "route='en5'"),
            (menu_join(LOG_SAE, route=""), "FAIL", "gw='none'"),   # an accepted join with no link of its own
            (menu_join(LOG_SAE, ping=five), "FAIL", "rx=598"),
            (menu_join(LOG_SAE, sae="sysctl: unknown oid 'machdep.piano_wifi_sae_state'\n"), "FAIL", "does not match"),
        ]
        for out, want, named in cases:
            result = self.rig.run(swap(HEALTHY, "ASSOCIATE accepted", out))
            status, detail = self.rig.rows["wifi-menu-join-600-ping"]
            self.assertEqual(status, want, (out, detail))
            self.assertIn(named, detail)
            self.assertEqual(result.returncode, 0 if want == "PASS" else 1, result.stdout)
        # a PASS records the word, the lane's counts and the soak on the row's own line
        self.rig.run(swap(HEALTHY, "ASSOCIATE accepted", menu_join(LOG_SAE)))
        detail = self.rig.rows["wifi-menu-join-600-ping"][1]
        for seen in ("h0c=0x00001000", "sae-lane joins=1 verified=1 sae-accepted=1",
                     "join-soak 600 sent, 600 received, 0.0% loss"):
            self.assertIn(seen, detail)


class ChecksFileTests(unittest.TestCase):
    """checks.tsv against this tree: every OID a command names is registered where the file says it is."""

    OID_SOURCES = {
        "kern.piano_bootargs": ("patches/k27/0076-*.patch", "OID_AUTO, piano_bootargs,"),
        "machdep.piano_cpuidle": ("patches/k27/0061-*.patch", "OID_AUTO, piano_cpuidle,"),
        "machdep.piano_sleep": ("patches/k27/0062-*.patch", "OID_AUTO, piano_sleep,"),
        "machdep.piano_dpu_idle_state": ("package/PianoDpu/DpuSlices.cpp", '"piano_dpu_idle_state"'),
        "machdep.piano_gpu_state": ("package/PianoA830/board/PianoA830.cpp", '"piano_gpu_state"'),
        "machdep.piano_sdam_survey": ("package/PianoDwc3/PianoDwc3.cpp", '"piano_sdam_survey"'),
        "machdep.piano_video_direct_state": ("package/PianoVideo/PianoVideoSysctl.cpp", '"piano_video_direct_state"'),
        "machdep.piano_video_vt_state": ("package/PianoVideo/PianoVideoSysctl.cpp", '"piano_video_vt_state"'),
        "machdep.piano_wifi_ps": ("package/PianoWifi/PianoWifi.cpp", '"piano_wifi_ps"'),
        "machdep.piano_wifi_sae": ("package/PianoWifi/PianoWifi.cpp", '"piano_wifi_sae"'),
        "machdep.piano_wifi_sae_state": ("package/PianoWifi/PianoWifi.cpp", '"piano_wifi_sae_state"'),
        "machdep.piano_fastrpc_state": ("package/PianoFastrpc/PianoFastrpc.cpp", '"piano_fastrpc_state"'),
        "machdep.piano_cdsp_state": ("package/PianoCdsp/PianoCdsp.cpp", '"piano_cdsp_state"'),
    }
    # Stock XNU sysctls in the k27 tree.
    STOCK = {"hw.ncpu", "hw.activecpu", "kern.bootargs", "kern.uuid", "kern.boottime", "kern.bootsessionuuid"}

    def setUp(self):
        self.checks = regress.load_checks(CHECKS)

    def test_the_rows_the_briefs_asked_for_are_here(self):
        ids = {check.id for check in self.checks}
        for wanted in ("cpus-8-online", "cpuidle-8-cpus-idle", "clock-rtc-cell-at-boot", "clock-boot-calendar",
                       "clock-wall-after-sync", "backlight-auto", "flips-over-copies-while-lit",
                       "ncm-no-ntb-in-timeouts", "sleep-no-selfwake", "smmu-translation-on",
                       "ws-mem-flat-idle", "hid-login-console-session", "video-core-not-quarantined", "vp9-first-psc-no-quarantine",
                       "aerial-hw-decode", "aerial-one-session", "boot-quiet-r1-not-disabled", "video-arena-kva",
                       "video-bring-up-no-quarantine",
                       "lock-screen-setting-untouched", "spotlight-flags-not-rewritten", "lw-quiet-active-resumed-at-login", "passd-owner-state-recorded",
                       "installer-hold-ended", "wifi-menu-join-600-ping", "wifi-phy-report-he-80",
                       "npu-cdsp-fastrpc-serving"):
            self.assertIn(wanted, ids)

    def test_the_attended_rows_are_never_owner_free(self):
        """The two rows that need the owner's own act or a finished install are listed, never run on an install."""
        attended = {check.id for check in self.checks if not check.owner_free}
        self.assertLessEqual({"sleep-key-press-wake", "passd-owner-state-recorded", "installer-hold-ended"}, attended)

    def test_a_video_core_that_failed_and_started_again_is_still_reported(self):
        check = next(check for check in self.checks if check.id == "video-bring-up-no-quarantine")
        stopped = VBRING + ("\n2026-12-27 03:00:00.000 Df kernel.development[0:b7e] (PianoVideo) PianoVideo: V9c controlled stop "
                            "generation 1 cause -9 watchdog 0 fault 00000000 live-arenas 2")
        self.assertEqual(regress.grade(check, VBRING, 0)[0], "PASS")
        self.assertEqual(regress.grade(check, stopped, 0)[0], "FAIL")
        self.assertEqual(regress.grade(check, VBRING_QUARANTINE, 0)[0], "FAIL")

    def test_gpu_fault_row_reports_counts_and_fails_on_recovery_with_restart(self):
        row = next(check for check in self.checks if check.id == "gpu-smmu-faults-recover-events-this-boot")
        self.assertTrue(row.owner_free)
        self.assertTrue(row.root)
        for faults, events, terminated, recoveries, lost, runs, want in (
            (0, 0, 0, 0, 0, 1, "PASS"),
            (2, 0, 2, 0, 0, 2, "PASS"),
            (2, 1, 2, 1, 0, 1, "PASS"),
            (0, 1, 0, 1, 0, "unknown", "PASS"),
            (2, 1, 2, 1, 0, 2, "FAIL"),
            (3, 3, 3, 2, 1, 1, "FAIL"),
            (1, 0, 2, 0, 0, 1, "FAIL"),
        ):
            output = (f"smmu_faults={faults} recover_events={events} pf_recovers=0 pf_charged_single=0 "
                      f"faults_terminated={terminated} recoveries={recoveries} lost_events={lost}\nws_runs={runs}\n")
            status, detail = regress.grade(row, output, 0)
            self.assertEqual(status, want, detail)
            for field, count in (("faults_terminated", terminated), ("recoveries", recoveries), ("lost_events", lost)):
                self.assertIn(f"{field}={count}", detail)
        self.assertEqual(regress.grade(row, "ws_runs=1\n", 0)[0], "SKIP")

    def test_wifi_phy_report_requires_the_he_80_join_on_an_attended_run(self):
        row = next(check for check in self.checks if check.id == "wifi-phy-report-he-80")
        self.assertFalse(row.owner_free)
        self.assertEqual(row.ledger, "26")
        self.assertIn("system_profiler SPAirPortDataType", row.command)
        # review N1: only the Current Network block is read (the Other Local Wi-Fi Networks list carries PHY Mode lines too)
        script = row.command.replace("/usr/sbin/system_profiler SPAirPortDataType 2>&1", "/bin/cat")
        report = ("Current Network Information:\n  home:\n      PHY Mode: 802.11n\n      Channel: 36 (5GHz, 20MHz)\n"
                  "Other Local Wi-Fi Networks:\n  other:\n      PHY Mode: 802.11ax\n      Channel: 149 (5GHz, 80MHz)\n")
        seen = subprocess.run(["/bin/sh", "-c", script], input=report, capture_output=True, text=True).stdout
        self.assertEqual(regress.grade(row, seen, 0)[0], "FAIL", seen)
        self.assertNotIn("149", seen)
        self.assertEqual(regress.grade(row, "      PHY Mode: 802.11ax\n      Channel: 36 (5GHz, 80MHz)\n", 0)[0], "PASS")
        for old_or_partial in ("      PHY Mode: 802.11n\n      Channel: 36 (5GHz, 20MHz)\n",
                               "      PHY Mode: 802.11ax\n      Channel: 36 (5GHz, 20MHz)\n",
                               "      PHY Mode: 802.11n\n      Channel: 36 (5GHz, 80MHz)\n"):
            self.assertEqual(regress.grade(row, old_or_partial, 0)[0], "FAIL")

    def test_npu_serving_row_passes_the_d1_form_and_fails_the_down_forms(self):
        """The NPU read-back: the D1 2026-12-16 pad1 state lines pass; enabled=0, up=0 and a missing OID fail."""
        row = next(check for check in self.checks if check.id == "npu-cdsp-fastrpc-serving")
        self.assertTrue(row.root)   # the state OIDs are root-only; the runner strips the sudo and reads as root
        self.assertEqual(regress.grade(row, FASTRPC_UP + "\n" + CDSP_UP + "\n", 0)[0], "PASS")
        down_fastrpc = FASTRPC_UP.replace("enabled=1", "enabled=0").replace("up=1", "up=0")
        self.assertEqual(regress.grade(row, down_fastrpc + "\n" + CDSP_UP + "\n", 0)[0], "FAIL")
        self.assertEqual(regress.grade(row, FASTRPC_UP + "\n" + CDSP_UP.replace("up=1", "up=0") + "\n", 0)[0], "FAIL")
        # a boot without the OIDs (the kexts off, or an older image): no state line at all
        self.assertEqual(regress.grade(row, "", 0)[0], "FAIL")
        self.assertEqual(regress.grade(row, "sysctl: unknown oid 'machdep.piano_fastrpc_state'\n"
                                           "sysctl: unknown oid 'machdep.piano_cdsp_state'\n", 0)[0], "FAIL")
        # the parked form (a shell still missing at stage 4) is the down state the row guards
        self.assertEqual(regress.grade(row, FASTRPC_PARKED + "\n" + CDSP_UP + "\n", 0)[0], "FAIL")

    def test_the_audit_rows_name_the_removed_line_in_their_known_positive(self):
        """Each defaults-audit row's known-positive names the failure form it guards against."""
        for name, text in (("lock-screen-setting-untouched", "askForPassword 0 -> 1"),
                           ("spotlight-flags-not-rewritten", "mdutil -i off"),
                           ("lw-quiet-active-resumed-at-login", "lw-quiet=not-resumed-at-login")):
            check = next(check for check in self.checks if check.id == name)
            self.assertIn(text, check.known_positive, name)
            self.assertTrue(check.verified.startswith("tooling/"), name)

    def test_lw_quiet_honors_the_opt_out_and_checks_enabled_audio_at_desktop_login(self):
        row = next(check for check in self.checks if check.id == "lw-quiet-active-resumed-at-login")
        self.assertTrue(row.root)   # the runner strips its leading sudo and runs the whole read-back as root
        with tempfile.TemporaryDirectory(prefix="regress-lw-quiet-") as tmp:
            command = row.command.removeprefix("sudo ")
            stubs = {
                "/usr/sbin/sysctl": '''case "$2" in
    kern.piano_bootargs) [ "$MERGED" != unavailable ] || exit 1; printf '%s\n' "$MERGED";;
    kern.bootargs) printf '%s\n' "$LEGACY";;
esac''',
                "/usr/bin/stat": 'printf "%s\n" "$CONSOLE"',
                "/usr/bin/pgrep": '''case "$*" in
    "-x -f /bin/sh /usr/local/libexec/piano-lw-quiet") [ "$JOB" = running ] && echo 122;;
    "-ox audiomxd") [ -n "$AUDIO" ] && echo 123;;
    *) exit 2;;
esac''',
                "/bin/ps": '[ -n "$4" ] && printf "%s\n" "$AUDIO"',
            }
            for tool, body in stubs.items():
                self.assertIn(tool + " ", command)
                stub = Path(tmp) / Path(tool).name
                stub.write_text("#!/bin/sh\n" + body + "\n")
                stub.chmod(0o700)
                command = command.replace(tool + " ", shlex.quote(str(stub)) + " ")

            defaults = dict(MERGED="", LEGACY="", JOB="running", CONSOLE="owner", AUDIO="Ss")
            cases = (
                ({}, "PASS", "lw-quiet=active\nlw-quiet=resumed-at-login"),
                (dict(MERGED="foo=1 piano-lw-quiet=0 bar=1", JOB="inactive", AUDIO=""), "PASS", "lw-quiet=opted-out"),
                (dict(MERGED="unavailable", LEGACY="piano-lw-quiet=0", JOB="inactive"), "PASS", "lw-quiet=opted-out"),
                (dict(LEGACY="piano-lw-quiet=0", JOB="inactive"), "FAIL", "lw-quiet=inactive"),
                (dict(MERGED="other-piano-lw-quiet=0 piano-lw-quiet=00", JOB="inactive"), "FAIL", "lw-quiet=inactive"),
                (dict(AUDIO="Ts"), "FAIL", "lw-quiet=not-resumed-at-login"),
                (dict(AUDIO="Z"), "FAIL", "lw-quiet=not-resumed-at-login"),
                (dict(AUDIO=""), "FAIL", "lw-quiet=not-resumed-at-login"),
                (dict(CONSOLE="loginwindow"), "FAIL", "lw-quiet=not-resumed-at-login"),
            )
            for overrides, expected, marker in cases:
                with self.subTest(overrides=overrides):
                    result = subprocess.run(["/bin/sh", "-c", command + '; echo "REGRESS-RC=$?"'],
                                            env={**os.environ, **defaults, **overrides},
                                            capture_output=True, text=True, check=True, timeout=5)
                    output, anchor, _ = result.stdout.rsplit("\n", 2)
                    self.assertEqual((anchor, result.stderr), ("REGRESS-RC=0", ""))
                    self.assertIn(marker, output)
                    self.assertEqual(regress.grade(row, output + "\n", 0)[0], expected)
                    if marker == "lw-quiet=opted-out":
                        self.assertEqual(output, marker)

    def test_a_nore_pattern_never_appears_in_its_own_predicate(self):
        """A `log show` row of the defaults audit does not spell its own `nore` pattern in its predicate: log's "Filtering the
        log data using" line quotes the predicate, and a boot's output must not fail its own row."""
        for check in self.checks:
            if not check.ledger.startswith("new ") or "log show" not in check.command:
                continue
            predicate = check.command.rsplit("--predicate '", 1)[1].rsplit("' ", 1)[0]
            for clause in check.rule:
                if clause.kind == "nore":
                    self.assertIsNone(clause.pattern.search(predicate), f"{check.id}: {clause.text} is spelled in its predicate")

    def test_cpuidle_reads_the_counters_of_every_cpu(self):
        # k27 0228: ret on the prime cores only while awake, on all in system sleep. The level line alone is not enough: the counters must agree with it.
        check = next(c for c in regress.load_checks(CHECKS) if c.id == "cpuidle-8-cpus-idle")
        prime = (0,) * 6
        for want, name, text in (
                ("PASS", "the prime cores only", cpuidle()),
                ("PASS", "extra metadata", cpuidle().replace("sleep 0)", "sleep 0, detail 3)")),
                ("PASS", "reordered CPUs", "\n".join(reversed(cpuidle().splitlines()))),
                ("FAIL", "duplicate in place of cpu3", cpuidle().replace("cpu3 ", "cpu2 ")),
                ("FAIL", "disabled cpu6", cpuidle().replace("sleep 0)", "sleep 0, ret off)")),
                ("PASS", "any count above 0", cpuidle(ret=prime + (1, 10 ** 12))),
                ("PASS", "after a system sleep, which parks every CPU in ret", cpuidle(slept=57)),
                ("FAIL", "cpu0-5 kept out of it (k27 0214, or a CPU lost at an earlier boot)", cpuidle().replace("awake WFI only", "ret off")),
                ("FAIL", "ret on every CPU", cpuidle(ret=(999,) * 8)),
                ("FAIL", "one entry on cpu3", cpuidle(ret=(0, 0, 0, 1, 0, 0, 2051, 1327))),
                ("FAIL", "one entry on cpu3 beside the ones in sleep", cpuidle(ret=(0, 0, 0, 1, 0, 0, 2051, 1327), slept=57)),
                ("FAIL", "none on cpu6", cpuidle(ret=prime + (0, 1327))),
                ("FAIL", "none on cpu7", cpuidle(ret=prime + (2051, 0))),
                ("FAIL", "on the prime cores in sleep only", cpuidle(ret=(0,) * 8, slept=57)),
                ("FAIL", "a deeper state on cpu2", cpuidle().replace("cpu2 state wfi entries 1452967 residency 23.1%, state ret entries 0 residency 22.9%",
                                                              "cpu2 state wfi entries 1452967 residency 23.1%, state ret entries 0 residency 22.9%, state cl5 entries 3 residency 0.1%")),
                ("FAIL", "a CPU without a line", cpuidle().replace("cpu4 state", "cpu4 not idle yet")),
                ("FAIL", "WFI everywhere", cpuidle(prime=0)),
                ("FAIL", "the other PSCI mode", cpuidle(mode="platform-coordinated")),
                ("FAIL", "the text of a kernel before 0182", "level 0 of 0, platform-coordinated mode, latency limit 44 us")):
            self.assertEqual(regress.grade(check, text, 0)[0], want, name)

    def test_every_oid_a_command_names_is_registered_in_the_tree(self):
        texts = [(check.command, check.verified) for check in self.checks] + [(regress.PROBE, "")]
        for command, verified in texts:
            for oid in set(re.findall(r"(?:machdep|hw|kern)\.[a-z0-9_.]+", command)):
                self.assertIn(oid, set(self.OID_SOURCES) | self.STOCK, f"{oid}: add it to OID_SOURCES with its registration")
                if oid in self.STOCK:
                    continue
                pattern, literal = self.OID_SOURCES[oid]
                files = [path for path in ROOT.glob(pattern) if path.is_file()]
                self.assertTrue(files, f"{oid}: {pattern} matches no file")
                self.assertTrue(any(literal in path.read_text(errors="replace") for path in files),
                                f"{oid}: no {pattern} file registers it as {literal}")
                if verified:
                    self.assertIn(pattern, verified, f"a row reading {oid} must name {pattern} in its verified column")
        self.assertTrue(any('"AppleARMBacklight"' in path.read_text(errors="replace")
                            for path in (ROOT / "package/PianoBacklight").glob("*.cpp")), "the ioreg class of the backlight rows")

    def test_verified_names_a_file_of_this_tree_or_says_unverified(self):
        for check in self.checks:
            named = re.findall(r"(?:package|patches|tooling)/[A-Za-z0-9_./*-]+", check.verified)
            self.assertTrue(named or check.verified.startswith("xnu ") or "UNVERIFIED" in check.verified, check.id)
            for name in named:
                self.assertTrue(any(path.is_file() for path in ROOT.glob(name)), f"{check.id}: {name} is not in this tree")

    def test_the_required_rows_cover_their_ledger_rows(self):
        ledger = " ".join(check.ledger for check in self.checks)
        for row in ("2", "5", "8", "19", "21", "25", "26", "28", "31", "35"):
            self.assertRegex(ledger, rf"(?<!\d){row}(?!\d)")

    def test_no_private_material_and_no_tab_inside_a_field(self):
        text = CHECKS.read_text()
        self.assertNotRegex(text, r"(?<!\d)(?:10|192|172)\.\d{1,3}\.\d{1,3}\.\d{1,3}(?!\d)")
        self.assertNotRegex(text, r"/Users/|(?:[0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2}|password|login\.secret")
        self.assertNotIn("\r", text)

    def test_a_command_that_changes_the_tablet_is_refused(self):
        for command in ("sudo pmset sleepnow", "/usr/bin/sysctl -w machdep.piano_sleep=0", "/bin/echo x >/tmp/y",
                        "defaults write a b", "launchctl list", "/bin/rm /tmp/y"):
            with self.assertRaisesRegex(regress.ConfigError, "not read-only"):
                regress.Check("\t".join(["x", "1", command, "re .", "known", "", "yes", "UNVERIFIED", ""]), 1)
        self.assertEqual(regress.Check("\t".join(["x", "1", "/usr/bin/log show 2>&1 | /usr/bin/true >/dev/null", "re .",
                                                  "known", "", "yes", "UNVERIFIED", ""]), 1).id, "x")
        # launchctl may only read the override table or the system helper's service state.
        row = lambda command: "\t".join(["x", "1", command, "re .", "known", "", "yes", "UNVERIFIED", ""])   # noqa: E731
        for command in ("/bin/launchctl print-disabled system; /bin/launchctl print-disabled gui/501",
                        "sudo launchctl print-disabled user/501 2>&1",
                        "sudo /bin/launchctl print system/com.unixnu.piano-system 2>/dev/null"):
            self.assertEqual(regress.Check(row(command), 1).id, "x")
        for command in ("launchctl print-disabled system; launchctl disable system/x", "launchctl print-disabled system/x",
                        "launchctl print system/com.apple.audiomxd", "launchctl print system/com.unixnu.piano-lw-quiet", "launchctl print system/com.unixnu.piano-system/extra",
                        "launchctl print-disabled", "launchctl print-disabled system >/tmp/x", "launchctl print-disabledx system",
                        "launchctl print-disabled gui/$(pmset sleepnow)"):
            with self.assertRaisesRegex(regress.ConfigError, "not read-only"):
                regress.Check(row(command), 1)

    def test_a_malformed_row_is_a_config_error(self):
        row = "\t".join(["x", "1", "true", "num (\\d+) -> n > 1", "known", "", "yes", "UNVERIFIED", ""])
        for bad in (row.replace("num (\\d+) -> n > 1", "maybe x"), row.replace("known", ""), row.replace("\tyes\t", "\tperhaps\t"),
                    row.replace("\t\t", "\tuptime>=x\t")):
            with self.assertRaises(regress.ConfigError):
                regress.Check(bad, 1)

    def fed(self, row, text):
        """A row's command after its first pipe, run on this host with `text` fed in place of the part before it."""
        command = next(check.command for check in self.checks if check.id == row)
        return subprocess.run(["/bin/sh", "-c", "cat | " + command.partition(" | ")[2]], input=text, capture_output=True,
                              text=True, timeout=60).stdout

    def test_the_awk_filters_read_the_captured_lines_as_intended(self):
        self.assertEqual(self.fed("aerial-one-session", LOG + AERIAL + "\n" + BESIDE.format(pid=900)), "aerial-pids 1 beside-admits 0\n")
        self.assertEqual(self.fed("aerial-one-session", LOG + AERIAL + "\n" + BESIDE.format(pid=527)), "aerial-pids 1 beside-admits 1\n")
        self.assertEqual(self.fed("aerial-one-session", LOG), "aerial-pids 0 beside-admits 0\n")

    def test_the_top_headroom_row_reads_the_plan_and_pram_as_the_rule_has_them(self):
        # synthetic ioreg lines (the layout of piano-memory-plan: version, level, banks, excluded, outside, 1, then the window
        # base, the window and MAIN's end as little-endian u64s; /pram reg: base, size): pad1 and pad2 under the rule, pad1 under
        # the old 4 MiB headroom. The row's awk is the only reader; the rule is judged by run-regress.py's grader.
        def ioreg(window_base, window, main_end, pram):
            plan = struct.pack("<6I5Q", 1, 0, 3, 3, 11, 1, window_base, window, main_end, 0x37f22d000, 300 << 20) + bytes(24)
            return (f'+-o chosen\n    | |   "piano-memory-plan" = <{plan.hex()}>\n==pram==\n'
                    f'+-o pram\n    | |   "reg" = <{struct.pack("<QQ", pram, 0x100000).hex()}>\n')
        self.assertEqual(self.fed("memplan-top-headroom-2mib", ioreg(0x880000000, 0x37fe00000, 0xc00000000, 0xbffe00000)),
                         "window-end 51537510400\npram 51537510400\nmain-end 51539607552\n")
        self.assertEqual(self.fed("memplan-top-headroom-2mib", ioreg(0x880000000, 0x57fe00000, 0xe00000000, 0xdffe00000)),
                         "window-end 60127444992\npram 60127444992\nmain-end 60129542144\n")
        self.assertEqual(self.fed("memplan-top-headroom-2mib", ioreg(0x880000000, 0x37fc00000, 0xc00000000, 0xbffe00000)),
                         "window-end 51535413248\npram 51537510400\nmain-end 51539607552\n")

    def test_the_menu_join_command_reads_both_log_shapes_and_the_no_join_shape(self):
        # The row's command on this host, the tablet's log, sysctl, route and ping answered from files: what the fake ssh
        # answers above is what the command prints.
        self.assertEqual(menu_join(LOG_SAE), MENU_SAE)
        self.assertEqual(menu_join(LOG_WPA2, sae=SAE_IDLE), MENU_WPA2)
        self.assertEqual(menu_join(JOIN_LOG, sae=SAE_IDLE, route=""), MENU_NONE)   # log show printed no event line
        self.assertEqual(menu_join("", sae=SAE_IDLE, route=""), MENU_NONE)   # log show printed nothing at all
        # the earlier accepted and refused lines of the boot follow the judged ones; no address is printed
        fallback = menu_join(LOG_FALLBACK, sae=SAE_IDLE)
        self.assertEqual(fallback, MENU_WPA2.replace("sae-accepted=0", "sae-accepted=1")
                         + ACCEPT_SAE + "\n" + PROFILE_SAE + "\n")
        for out in (MENU_SAE, MENU_WPA2, MENU_NONE, fallback):
            self.assertNotIn("example-gateway", out)

    def test_the_menu_join_lines_are_the_code_s_format(self):
        # The fixtures above and the command's patterns follow these format strings and names: a change to one moves the row.
        front = (ROOT / "package/PianoWifi/PianoWifi80211.h").read_text()
        self.assertIn('IOLog("PianoWifi80211: %s\\n", line);', front)
        self.assertIn('"%s: ASSOCIATE accepted: layout %u; h08 %08x h0c %08x; upper auth %s; credential length %u cipher %u; "',
                      front)
        core = (ROOT / "package/PianoWifi/PianoWifi.cpp").read_text()
        self.assertIn("PianoWifiMenuJoinProfile: menu join profile set (generation %u): a network name of %u byte(s), %s%s, "
                      "the access point %s (none of it is logged)", core)
        self.assertIn("igtk_refused=%u joins=%u verified=%u confirm_mismatch=%u h2e_commits=%u", core)
        for name in ('"WPA2-PSK"', '"WPA3-SAE"'):
            self.assertIn(name, (ROOT / "package/PianoWifi/WifiProfile.h").read_text())
        for name in ('return "WPA3_SAE";', 'return "WPA2_PSK";', 'return "FT_SAE";'):
            self.assertIn(name, (ROOT / "package/PianoWifi/WifiApple80211.h").read_text())


if __name__ == "__main__":
    unittest.main()
