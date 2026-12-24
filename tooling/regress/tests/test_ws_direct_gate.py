#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""ws-direct-gate.py: the HARD WindowServer-on-Direct gate. Events shaped like pad1 S36p38 12-15 (the render lane's
wsd-slot-125151 read: the known-positive failure snippet, as `log show --style ndjson` records) and a fake transport
that answers the gate's reads; each of the review's false-PASS paths (rv-ws-direct-gate, 12-15) has a case."""
import base64
import gzip
import hashlib
import json
import re
import runpy
import subprocess
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
TOOL = HERE.parent / "ws-direct-gate.py"
G = runpy.run_path(str(TOOL))
BOOT = "C3EA3175-391C-4A9B-9952-07159ED6758F"
OTHER_BOOT = "0D0D0D0D-391C-4A9B-9952-07159ED6758F"
MARK = "piano-ws-direct-gate mark 0123456789ab"
T0 = 1797300000   # window start (epoch)
CRYPTEX = "/System/Volumes/Preboot/Cryptexes/App/System/Library/Frameworks/" + G["BUNDLE"] + "/Contents/MacOS"


def stamp(epoch):
    from datetime import datetime, timezone, timedelta
    return datetime.fromtimestamp(epoch, timezone(timedelta(hours=8))).strftime("%Y-%m-%d %H:%M:%S.%f%z")


def ev(offset, process, pid, message, subsystem="", category="", boot=BOOT):
    return {"eventType": "logEvent", "bootUUID": boot, "timestamp": stamp(T0 + offset), "processID": pid,
            "processImagePath": f"/somewhere/{process}", "subsystem": subsystem, "category": category, "eventMessage": message}


# Real lines of pad1 S36p38 12:39-12:57 (WindowServer pid 169; RenderBox clients ControlCenter, dock.extra).
CA = ("com.apple.coreanimation", "Metal")
FAILING = [
    ev(10, "WindowServer", 169, "Failed to allocate MTLTexture", *CA),
    ev(11, "WindowServer", 169, "Failed to allocate MTLTexture from IOSurface 0x23.", *CA),
    ev(12, "WindowServer", 169, "nil linear texture from buffer: [b:1223c0000 o:0000 l:120000], w:384 h:384 bpr:3072 bpi:1179648", *CA),
    ev(13, "WindowServer", 169, "MTLCommandBuffer 0x9a1, protection 0x0, label com.apple.coreanimation.command-buffer, error = SYSMEM pass build failed (2)", *CA),
    ev(14, "WindowServer", 169, "Detected command buffer completion failure.  Error code = 0x1", "com.apple.SkyLight", "default"),
    ev(15, "ControlCenter", 10308, "unable to create texture: [96, 64, 1], 253, 3", "com.apple.renderbox", "error"),
    ev(16, "com.apple.dock.extra", 10338, "unable to create texture: [224, 224, 1], 253, 3", "com.apple.renderbox", "error"),
    ev(17, "WindowServer", 169, "Failed to allocate 262144-byte Metal buffer", *CA),
    ev(18, "WindowServer", 169, "MTLCommandBuffer 0x9b0, protection 0x0, label (null), error = PianoA830 render aperture exhausted", *CA),
    ev(19, "WindowServer", 169, "MTLCommandBuffer 0x9c0, protection 0x0, label (null), error = missing render BO range", *CA),
    ev(20, "WindowServer", 169, "MTLCommandBuffer 0x9d0, protection 0x0, label (null), error = attribute 0 used_mask names components the format has not", *CA),
    ev(21, "WindowServer", 169, "MTLTexture creation failed", "com.apple.SkyLight", "default"),
    ev(22, "Finder", 512, "Direct timeout site=present count=1", "com.unixnu.piano.direct", "failure"),
]
DISPLAY = ev(30, "kernel", 0, "PianoA830: R3b DISPLAY at-us=132218990 period-us=10000362 submitted=1107 shown=1083 dropped=0")
MARKER = ev(300, "logger", 4242, MARK)
# The reading tools' own records carry every pattern text (log logs its arguments; sudo its COMMAND=): never counted.
TOOLS = [ev(301, "log", 4300, f"log run noninteractively, args: '--predicate' 'eventMessage CONTAINS \"nil linear texture\" OR \"{MARK}\"'"),
         ev(301, "sudo", 4299, "leo : COMMAND=/bin/sh -c 'Failed to allocate MTLTexture; SYSMEM pass build failed'")]
CLEAN = [ev(40, "WindowServer", 169, "move_cursor: reset cursor display", "com.apple.SkyLight", "default"),
         ev(41, "Safari", 900, "Failed to allocate something unrelated", "com.apple.Metal", "default")]
GOOD_WS = {"void": [], "fail": [], "spinners": {"ControlCenter": 0.4}}

# Real lines of pad1 installed S41 12-15 23:08-23:44 (20261215-pad1-render-errors cap-2345, WindowServer pid 170): every
# PATTERN read 0 while our own Direct accounting counted 5,622 failed WindowServer command buffers and the RenderBox
# clients failed their FramebufferFetch pipelines (owner: black Finder sidebar, toolbar without glyphs).
DF = ("com.unixnu.piano.direct", "failure")
FFETCH = ("op=newRenderPipeline class=compiler_error feature=unknown detail=unsupported: FramebufferFetch; needs "
          "AnyOf([[Feature(RasterizationOrderColorAttachmentAccess)], [Feature(FragmentShaderPixelInterlock)]])")
S41_DIRECT = [
    ev(60, "WindowServer", 170, "direct-failure first reason=command_buffer_failed count=1 op=command_buffer detail=Invalid Direct shared event signal", *DF),
    ev(61, "WindowServer", 170, "direct-failure first reason=selector_fallthrough count=1 class=NAMDirectSharedEvent selector=eventPort source=direct_unsupported", *DF),
    ev(62, "WindowServer", 170, "direct-failure summary total=23409 selector_fallthrough=17808 creation_buffer_refused=1 creation_texture_refused=3 command_buffer_failed=5597", *DF),
    ev(72, "WindowServer", 170, "direct-failure summary total=23509 selector_fallthrough=17883 creation_buffer_refused=1 creation_texture_refused=3 command_buffer_failed=5622", *DF),
    ev(63, "ControlCenter", 8574, "direct-failure summary total=29 dispatch_variant_failed=29", *DF),
    ev(64, "loginwindow", 173, "direct-failure milestone reason=dispatch_variant_failed count=100 " + FFETCH, *DF),
    ev(65, "com.apple.dock.extra", 8605, "direct-failure first reason=command_buffer_failed count=1 op=command_buffer detail=unsupported Direct color clear format", *DF),
]


def graded(events, start=T0, end=T0 + 310):
    return G["count"](events, MARK, BOOT, start, end)


class Patterns(unittest.TestCase):
    def test_known_positive_snippet_fails_every_kind(self):
        result = graded(FAILING + [DISPLAY, MARKER] + TOOLS)
        for name, _, _, _ in G["PATTERNS"]:
            self.assertGreaterEqual(result["counts"][name], 1, name)
        self.assertEqual(result["counts"]["ca-metal-alloc"], 3)   # MTLTexture, from IOSurface, Metal buffer
        self.assertEqual((result["display"], result["markers"]), (1, 1))
        status, why = G["verdict"](result, 310, 300, GOOD_WS)
        self.assertEqual(status, "FAIL")
        self.assertIn("skylight-cb-completion=1 (WindowServer 1)", why)

    def test_s41_direct_client_failures_fail(self):
        # known-positive (owner 12-15 23:5x): the cap-2345 counts FAIL although every PATTERN reads 0
        result = graded(S41_DIRECT + [DISPLAY, MARKER] + TOOLS + CLEAN)
        self.assertFalse(any(result["counts"].values()), result["counts"])
        self.assertEqual(result["direct"]["WindowServer"]["command_buffer_failed"], 5622)   # highest cumulative, not a sum
        self.assertEqual(result["direct"]["WindowServer"]["selector_fallthrough"], 17883)
        status, why = G["verdict"](result, 310, 300, GOOD_WS)
        self.assertEqual(status, "FAIL")
        for text in ("direct command_buffer_failed@WindowServer=5622", "direct selector_fallthrough@WindowServer=17883",
                     "direct dispatch_variant_failed@ControlCenter=29", "direct dispatch_variant_failed@loginwindow=100",
                     "direct command_buffer_failed@com.apple.dock.extra=1"):
            self.assertIn(text, why)
        self.assertNotIn("creation_texture_refused", why)   # not a graded reason

    def test_direct_allowance_and_exempt_tools(self):
        allow = G["parse_allow"](["WindowServer:command_buffer_failed=5622", "WindowServer:selector_fallthrough=20000",
                                  "*:dispatch_variant_failed=100", "com.apple.dock.extra:command_buffer_failed=1"])
        self.assertEqual(G["verdict"](graded(S41_DIRECT + [DISPLAY, MARKER]), 310, 300, GOOD_WS, allow=allow)[0], "PASS")
        allow[("WindowServer", "command_buffer_failed")] = 5621
        status, why = G["verdict"](graded(S41_DIRECT + [DISPLAY, MARKER]), 310, 300, GOOD_WS, allow=allow)
        self.assertEqual(status, "FAIL")
        self.assertIn("direct command_buffer_failed@WindowServer=5622 (allowance 5621)", why)
        gb = ev(66, "Geekbench 7", 9000, "direct-failure summary total=40 command_buffer_failed=40", *DF)
        result = graded([gb, DISPLAY, MARKER])
        self.assertEqual(result["direct_exempt"]["Geekbench 7"]["command_buffer_failed"], 40)
        self.assertEqual(G["verdict"](result, 310, 300, GOOD_WS)[0], "PASS")
        with self.assertRaises(ValueError):
            G["parse_allow"](["WindowServer:creation_texture_refused=3"])

    def test_direct_instances_add_up_and_other_scopes_do_not_count(self):
        second = ev(80, "WindowServer", 171, "direct-failure first reason=command_buffer_failed count=1 op=command_buffer", *DF)
        result = graded(S41_DIRECT + [second])
        self.assertEqual(result["direct"]["WindowServer"]["command_buffer_failed"], 5623)
        elsewhere = ev(81, "Finder", 512, "direct-failure summary total=9 command_buffer_failed=9", "com.apple.Metal", "default")
        self.assertEqual(graded([elsewhere])["direct"], {})

    def test_clean_desktop_passes(self):
        result = graded([DISPLAY, MARKER] + TOOLS + CLEAN)
        self.assertFalse(any(result["counts"].values()), result["counts"])
        self.assertEqual(G["verdict"](result, 310, 300, GOOD_WS)[0], "PASS")

    def test_tools_records_never_count(self):
        result = graded(TOOLS)
        self.assertFalse(any(result["counts"].values()))
        self.assertEqual(result["markers"], 0)

    def test_scopes(self):
        other = [ev(50, "Finder", 512, "Detected command buffer completion failure.  Error code = 0x1", "com.apple.SkyLight", "default"),
                 ev(51, "Finder", 512, "Failed to allocate MTLTexture from IOSurface 0x2.", *CA)]
        result = graded(other)
        self.assertEqual(result["counts"]["skylight-cb-completion"], 0)
        self.assertEqual(result["counts"]["ca-metal-alloc"], 1)
        self.assertEqual(graded(CLEAN)["counts"]["ca-metal-alloc"], 0)

    def test_marker_zero_is_void_even_with_failures(self):
        # The live 12-15 run printed marker=0 with failures counted: a known-positive missing is VOID, never FAIL.
        result = graded(FAILING + [DISPLAY])
        self.assertEqual(G["verdict"](result, 310, 300, GOOD_WS)[0], "VOID")
        self.assertEqual(G["verdict"](graded(FAILING + [MARKER]), 310, 300, GOOD_WS)[0], "VOID")

    def test_stale_or_replayed_positives_do_not_count(self):
        # review P1 2: a display row of another boot / outside the window, a logger row that only mentions the marker.
        stale = [ev(30, "kernel", 0, DISPLAY["eventMessage"], boot=OTHER_BOOT), ev(-86400, "kernel", 0, DISPLAY["eventMessage"]),
                 ev(300, "logger", 4242, f'replay: log show --predicate "eventMessage CONTAINS {MARK}"')]
        result = graded(stale + [MARKER])
        self.assertEqual(result["display"], 0)
        self.assertEqual(result["markers"], 1)
        self.assertEqual(result["stale"], 2)
        self.assertEqual(G["verdict"](result, 310, 300, GOOD_WS)[0], "VOID")
        self.assertEqual(graded([DISPLAY, ev(300, "logger", 1, "x " + MARK)])["markers"], 0)
        failure_elsewhere = ev(10, "WindowServer", 169, "nil linear texture", *CA, boot=OTHER_BOOT)
        self.assertEqual(graded([failure_elsewhere, DISPLAY, MARKER])["counts"]["nil-linear-texture"], 0)

    def test_short_window_and_ws_facts(self):
        both = graded([DISPLAY, MARKER])
        self.assertEqual(G["verdict"](both, 120, 300, GOOD_WS)[0], "VOID")
        self.assertEqual(G["verdict"](both, 310, 300, dict(GOOD_WS, void=["the crash report scan failed"]))[0], "VOID")
        self.assertEqual(G["verdict"](both, 310, 300, dict(GOOD_WS, fail=["WindowServer runs 3 -> 4"]))[0], "FAIL")
        self.assertEqual(G["verdict"](both, 310, 300, dict(GOOD_WS, spinners={"ControlCenter": 99.0}))[0], "FAIL")
        self.assertEqual(G["verdict"](both, 310, 300, dict(GOOD_WS, spinners={"ControlCenter": 9.9}))[0], "PASS")

    def test_predicate(self):
        pred = G["predicate"](MARK)
        for _, process, scope, text in G["PATTERNS"]:
            self.assertIn(f'eventMessage CONTAINS "{text}"', pred)
        self.assertIn(f'(process == "logger" AND eventMessage == "{MARK}")', pred)
        self.assertIn('subsystem == "com.unixnu.piano.direct" AND category == "failure" AND eventMessage CONTAINS "direct-failure"', pred)
        self.assertNotIn("'", pred)

    @unittest.skipUnless(Path("/usr/bin/log").exists(), "no unified log on this host")
    def test_predicate_parses_with_log_show(self):
        result = subprocess.run(["/usr/bin/log", "show", "--last", "2s", "--style", "ndjson", "--predicate", G["predicate"](MARK)],
                                capture_output=True, text=True, timeout=120)
        self.assertEqual(result.returncode, 0, result.stderr[-400:])
        self.assertIn('"finished"', result.stdout)

    def test_abi6_bundle_anchor_does_not_accept_abi5(self):
        self.assertEqual(G["BUNDLE"], "NativeAdrenoMetal6.bundle")
        good = "/System/Library/Extensions/NativeAdrenoMetal6.bundle/Contents/MacOS/NativeAdrenoMetal"
        old = "/System/Library/Extensions/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal"
        other = "/System/Library/Extensions/NativeAdrenoMetal60.bundle/Contents/MacOS/NativeAdrenoMetal"
        self.assertEqual(G["on_direct"]([("0123456789abcdef", good),
                                         ("0123456789abcdef", "/System/Library/Extensions/NativeAdrenoMetal6.bundle/Contents/MacOS/libpiano_a830_direct.dylib")]),
                         (True, ""))
        self.assertFalse(G["MAPPED"].search(old))
        self.assertFalse(G["MAPPED"].search(other))
        self.assertIn(re.escape(G["BUNDLE"]) + "/Contents/MacOS/", G["PROBE"])

    def test_units(self):
        self.assertEqual(G["etime_seconds"]("2-00:00:01"), 172801)
        self.assertIsNone(G["etime_seconds"](""))
        self.assertAlmostEqual(G["cpu_seconds"]("10:02.32"), 602.32)
        self.assertAlmostEqual(G["cpu_seconds"]("1:00:00.50"), 3600.5)
        self.assertEqual(G["event_epoch"](stamp(T0)), T0)


def probe(now, dock="700", dock_etime="20:00", ws="169", ws_etime="02:00:00", runs="3", console="leo", boot=BOOT,
          maps=("NativeAdrenoMetal", "libpiano_a830_direct.dylib"), spin=(("4100", "ControlCenter", "0:10.00"),), lsof_rc="0"):
    lines = [f"console={console}", f"now={now}", f"boot={boot}", f"dock={dock}", f"dock_etime={dock_etime}", f"ws={ws}",
             f"ws_etime={ws_etime}", f"ws_runs={runs}", f"lsof_rc={lsof_rc}"]
    lines += [f"map: 0123456789abcdef {CRYPTEX}/{name}" for name in maps]
    lines.append("ws_res=residency 0 pid=169 name=WindowServer state=live imports=40 import-bytes=500000000 window=11270000000")
    lines += [f"ps: {pid} {cpu} /System/Library/CoreServices/{name}.app/Contents/MacOS/{name}" for pid, name, cpu in spin]
    return "\n".join(lines) + "\n"


def logshow(events, ips="0", ips_rc="0", rc="0", corrupt=False, unfinished=False, cap=G["TRANSFER_CAP"]):
    """The tablet's answer to the log show read: counts over the whole read, the known-positive lines and the head."""
    lines = [json.dumps(e) for e in events] + ([] if unfinished else [json.dumps({"count": len(events), "finished": 1})])
    kp = ([l for l in lines if MARK in l][:10] + [l for l in lines if G["KNOWN_POSITIVE"] in l][:cap]
          + [l for l in lines if "direct-failure" in l][:cap])
    parts = {"kp": "".join(l + "\n" for l in kp), "head": "".join(l + "\n" for l in lines[:cap])}
    meta = [f"ips_rc={ips_rc}", f"ws_ips={ips}", f"logshow_rc={rc}", f"lines={len(lines)}", f"trailer={lines[-1] if lines else ''}"]
    meta += [f"hits_{name}={sum(text in l for l in lines)}" for name, _, _, text in G["PATTERNS"]]
    meta += [f"sha_{k}={hashlib.sha256(v.encode()).hexdigest()} {len(v.splitlines())}" for k, v in parts.items()]
    body = "".join(f"== {k}\n" + base64.b64encode(gzip.compress((v[:-5] if corrupt and v else v).encode())).decode() + "\n"
                   for k, v in parts.items())
    return "\n".join(meta) + "\nerr=\n" + body + "== end\n"


class FakeTransport:
    def __init__(self, events, first=None, last=None, **logkw):
        self.calls, self.events, self.logkw = [], events, logkw
        self.first = first or probe(T0 + 5)
        self.last = last or probe(T0 + 310, spin=(("4100", "ControlCenter", "0:12.00"),))

    def settled(self, what, command, timeout, sudo=False):
        self.calls.append((what, command, sudo))
        answer = {"first read": self.first, "marker": "", "last read": self.last}.get(what)
        return 0, answer if answer is not None else logshow(self.events, **self.logkw), 1, 0


class Flow(unittest.TestCase):
    def run_gate(self, transport, since="now", cap=G["TRANSFER_CAP"]):
        slept = []
        with tempfile.TemporaryDirectory() as tmp:
            status, why, result = G["gate"](transport, 300, Path(tmp), since=since, sleep=slept.append, nonce="0123456789ab",
                                            transfer_cap=cap)
            self.assertTrue((Path(tmp) / "ws-direct-gate.log").is_file())
        return status, why, result, slept

    def test_clean_direct_desktop_passes(self):
        transport = FakeTransport([DISPLAY, MARKER] + CLEAN)
        status, why, result, slept = self.run_gate(transport)
        self.assertEqual(status, "PASS", why)
        self.assertEqual(slept, [302])
        self.assertIn("ControlCenter 0.7%", why)   # 2 s CPU over 305 s
        self.assertIn("import-bytes 500000000->500000000 of window 11270000000", why)
        self.assertTrue(all(sudo for what, _, sudo in transport.calls if what != "marker"))
        self.assertIn(G["predicate"](MARK), transport.calls[-1][1])

    def test_failing_desktop_fails(self):
        self.assertEqual(self.run_gate(FakeTransport([DISPLAY, MARKER] + FAILING))[0], "FAIL")

    def test_direct_client_failures_fail_past_the_head_cap(self):
        noise = [ev(40 + i % 200, "WindowServer", 170, "move_cursor: reset cursor display", "com.apple.SkyLight", "default")
                 for i in range(30)]
        status, why, result, _ = self.run_gate(FakeTransport(noise + S41_DIRECT + [DISPLAY, MARKER]), cap=10)
        self.assertEqual(status, "FAIL", why)
        self.assertIn("direct command_buffer_failed@WindowServer=5622", why)

    def test_large_read_counts_on_the_tablet(self):
        # pad1 S36p38 12-15: 1.8 M matching events. Only the head and the known-positives are sent; the counts are the
        # tablet's over every line, the known-positives still come from their own whole section (they sit at the end here).
        flood = [ev(10 + i * 0.01, "ControlCenter", 10308, "unable to create texture: [96, 64, 1], 253, 3",
                    "com.apple.renderbox", "error") for i in range(50)]
        transport = FakeTransport(flood + [DISPLAY, MARKER], cap=8)
        status, why, result, _ = self.run_gate(transport, cap=8)
        self.assertEqual(status, "FAIL", why)
        self.assertEqual(result["counts"]["renderbox-texture"], 50)
        self.assertEqual((result["display"], result["markers"]), (1, 1))
        self.assertEqual(result["events"], (52, False))
        # Only events the predicate matched reach the file: a clean desktop's are the known-positives.
        clean = FakeTransport([DISPLAY] * 20 + [MARKER], cap=8)
        self.assertEqual(self.run_gate(clean, cap=8)[0], "PASS")
        no_marker = FakeTransport(flood + [DISPLAY], cap=8)
        self.assertEqual(self.run_gate(no_marker, cap=8)[0], "VOID")

    def test_window_starts_at_the_event_not_before(self):
        # review P1 1: --since now starts at this run's first read, not at an old Dock's start.
        transport = FakeTransport([DISPLAY, MARKER])
        self.run_gate(transport, since="now")
        self.assertIn(f'--start "$(date -r {T0 + 5} ', transport.calls[-1][1])
        transport = FakeTransport([DISPLAY, MARKER])
        self.run_gate(transport, since="dock")
        self.assertIn(f'--start "$(date -r {T0 + 5 - 900} ', transport.calls[-1][1])   # a 20 min desktop: 900 s back

    def test_desktop_changes_in_the_window(self):
        status, why, _, _ = self.run_gate(FakeTransport([DISPLAY, MARKER], last=probe(T0 + 310, console="root", dock="")))
        self.assertEqual(status, "VOID", why)
        status, why, _, _ = self.run_gate(FakeTransport([DISPLAY, MARKER], last=probe(T0 + 310, dock="901")))
        self.assertEqual(status, "FAIL", why)
        self.assertIn("the Dock restarted", why)

    def test_turnip_fallback_desktop_is_void(self):
        # review P1 5: the worst one. No Direct mapped, or the Turnip ICD mapped -> not shown to run on Direct.
        hybrid = ("NativeAdrenoMetal", "libpiano_a830_direct.dylib", "libvulkan_freedreno.dylib")
        for maps in (("NativeAdrenoMetal",), hybrid, ()):
            transport = FakeTransport([DISPLAY, MARKER], first=probe(T0 + 5, maps=maps), last=probe(T0 + 310, maps=maps))
            status, why, _, _ = self.run_gate(transport)
            self.assertEqual(status, "VOID", (maps, why))
        status, why, _, _ = self.run_gate(FakeTransport([DISPLAY, MARKER], last=probe(T0 + 310, lsof_rc="1")))
        self.assertEqual(status, "VOID", why)

    def test_incomplete_read_is_void(self):
        # review P1 3: every event is transferred and checked against log's own count, no head cut.
        for kw in ({"corrupt": True}, {"unfinished": True}, {"rc": "1"}):
            status, why, _, _ = self.run_gate(FakeTransport([DISPLAY, MARKER] + FAILING, **kw))
            self.assertEqual(status, "VOID", (kw, why))

    def test_unreadable_crash_scan_or_ws_age_is_void(self):
        # review P1 4: a failed scan or an unreadable WindowServer age never certifies a clean result.
        self.assertEqual(self.run_gate(FakeTransport([DISPLAY, MARKER], ips_rc="1"))[0], "VOID")
        status, why, _, _ = self.run_gate(FakeTransport([DISPLAY, MARKER], last=probe(T0 + 310, ws_etime="")))
        self.assertEqual(status, "VOID", why)
        self.assertEqual(self.run_gate(FakeTransport([DISPLAY, MARKER], ips="1"))[0], "FAIL")
        status, why, _, _ = self.run_gate(FakeTransport([DISPLAY, MARKER], last=probe(T0 + 310, runs="4")))
        self.assertEqual(status, "FAIL", why)
        status, why, _, _ = self.run_gate(FakeTransport([DISPLAY, MARKER], last=probe(T0 + 310, ws="9001", ws_etime="01:00")))
        self.assertEqual(status, "FAIL", why)

    def test_spinner_over_limit_fails(self):
        transport = FakeTransport([DISPLAY, MARKER], last=probe(T0 + 310, spin=(("4100", "ControlCenter", "5:10.00"),)))
        status, why, _, _ = self.run_gate(transport)
        self.assertEqual(status, "FAIL", why)
        self.assertIn("spinner ControlCenter", why)

    def test_login_window_is_void(self):
        self.assertEqual(self.run_gate(FakeTransport([], first=probe(T0, console="root", dock="", dock_etime="")))[0], "VOID")


class Cli(unittest.TestCase):
    def test_count_mode(self):
        with tempfile.TemporaryDirectory() as tmp:
            bad, good = Path(tmp) / "bad.ndjson", Path(tmp) / "good.ndjson"
            bad.write_text("".join(json.dumps(e) + "\n" for e in FAILING + [DISPLAY, MARKER]))
            good.write_text("".join(json.dumps(e) + "\n" for e in [DISPLAY, MARKER] + CLEAN + TOOLS))
            run = lambda f, *extra: subprocess.run(["python3", str(TOOL), "--count", str(f), "--boot", BOOT, "--start", str(T0),
                                                    "--end", str(T0 + 310), *extra], capture_output=True, text=True, timeout=60)
            self.assertEqual(run(bad, "--marker", MARK).returncode, 1)
            self.assertEqual(run(good, "--marker", MARK).returncode, 0)
            self.assertEqual(run(good, "--marker", "").returncode, 2)   # an empty marker is refused (argparse error)

    def test_count_direct_on_a_compact_capture(self):
        # the shape of cap-2345/10-log.txt (`log show --style compact`)
        lines = ["2026-12-15 23:44:44.529 E  WindowServer[170:298] [com.unixnu.piano.direct:failure] direct-failure summary "
                 "total=23509 selector_fallthrough=17883 creation_buffer_refused=1 creation_texture_refused=3 command_buffer_failed=5622",
                 "2026-12-15 23:41:37.042 E  ControlCenter[8574:4715] [com.unixnu.piano.direct:failure] direct-failure summary "
                 "total=29 dispatch_variant_failed=29",
                 "2026-12-15 23:14:00.513 F  com.apple.dock.extra[8605:47e0] [com.unixnu.piano.direct:failure] direct-failure "
                 "first reason=command_buffer_failed count=1 op=command_buffer detail=unsupported Direct color clear format",
                 "2026-12-15 23:44:00.000 E  WindowServer[170:298] [com.apple.SkyLight:default] move_cursor: reset cursor display"]
        with tempfile.TemporaryDirectory() as tmp:
            f = Path(tmp) / "cap.txt"
            f.write_text("\n".join(lines) + "\n")
            run = lambda *extra: subprocess.run(["python3", str(TOOL), "--count-direct", str(f), *extra], capture_output=True,
                                                text=True, timeout=60)
            r = run()
            self.assertEqual(r.returncode, 1, r.stdout)
            self.assertIn("direct command_buffer_failed@WindowServer=5622", r.stdout)
            self.assertIn("direct dispatch_variant_failed@ControlCenter=29", r.stdout)
            r = run("--direct-allow", "WindowServer:command_buffer_failed=6000", "--direct-allow", "WindowServer:selector_fallthrough=20000",
                    "--direct-allow", "*:dispatch_variant_failed=30", "--direct-allow", "com.apple.dock.extra:command_buffer_failed=1")
            self.assertEqual(r.returncode, 0, r.stdout)


if __name__ == "__main__":
    unittest.main()
