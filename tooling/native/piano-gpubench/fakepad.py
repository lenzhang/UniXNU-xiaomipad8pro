#!/usr/bin/env python3
"""A pad in miniature for test-headroom-run.py: every command mem-headroom-run.sh reads on a tablet, answered from one state file.

  FAKEPAD_STATE=<file> FAKEPAD_VARIANT=<name> <shim> ARGS...      with a shim named sysctl, vm_stat, pgrep, log, piano-gpubench
                                                                or piano-anonhog (a copy or a link of this file)

The state is what the kernel and the climb would keep: the bytes held, what is parked, volatile or purged, the pressure level and
its counters. A climb (the shim's piano-gpubench, or the real binary through the state's alloc_out / wire_out files: held and wired
bytes are read from its output, its activity from the file's time) makes the figures; --wire-hold notes a shortage at shortage_at.
The level is the kernel's answer to what the hogs hold (piano-anonhog: the real tool's lines and signals, a step a second):
warning from HOG_WARN_MB, critical from HOG_CRIT_MB. A change is a pressure pass: the cache step purges the volatile bytes first,
then the background step parks the quiet connection. The quiet rule is the kernel's: a connection whose last activity is quiet_s
old is parked at the normal level (the kernel's is 10 s; the tests use 8), 1 s old from the warning level.
The state's variant (a comma-separated list) names what is broken: no-park, no-background, no-reclaimed, level-stuck (the hogs never
raise the level), level-jump (the level goes from normal straight to critical: one reading is both), purge-stuck, cache-late (the
cache step purges only CACHE_LATE_S after the level: the background step is seen first), purge-on-release (the texture is purged
when the level is 0 again, after the climb's window), hog-blind (the hog neither sees its parent die nor hears its alarm: only the
session's timer ends it), refused (the climb is refused once 2 GiB are held), no-shortage, deadlock (the wire allocator ignores
TERM), wired-stays (wired never comes back), ws-restart (WindowServer has another pid at the end), callfailed (a `call failed`
line after the resume), no-ledger. FAKEPAD_OLD makes the shim an old binary without the headless modes; FAKEPAD_NO_LEVEL hides
the pressure ledger's OIDs. The readers run under the
state's lock: a reading is where the kernel's notes are made (the level against the hogs' bytes; the wired bytes of the real
allocator are what notes the shortage, as the wiring thread itself would)."""
import fcntl
import json
import os
import signal
import sys
import time

GIB = 1 << 30
MB = 1 << 20
TEX = 64 * MB
HOG_WARN_MB = 1024   # the level is warning once the hogs hold this much
HOG_CRIT_MB = 2048   # ... and critical from here: a climb crosses the soft, then the critical threshold
HOG_STEP_S = 1.0     # a hog's step takes this long: the runner's 2 s readings see the levels
CACHE_LATE_S = 4.0   # cache-late: the cache step's purge comes this long after the level
BASE = {"variant": "good", "quiet_s": 4.0, "held": 0, "held_max": 0, "alloc_out": "", "wire_out": "", "activity": 0.0,
        "volatile": 0, "purged": 0, "parked": False, "parked_at": 0.0, "last_purge": 0.0, "level": 0, "changes": 0,
        "shortages": 0, "passes": 0, "calls": 0, "refused_memory": 0, "refused_iova": 0, "boalloc_fails": 0, "wire": 0,
        "shortage_at": 128 * MB, "levels": [], "events": [], "cache_due": 0.0, "parked_seen": False, "hogs": {}, "tex_purges": 0, "callfailed_at": "",
        "ws": "4242", "ws_reads": 0, "log_ok": True, "peak": 0}


def load():
    with open(os.environ["FAKEPAD_STATE"]) as f:
        fcntl.flock(f, fcntl.LOCK_SH)
        return json.load(f)


def update(fn):
    with open(os.environ["FAKEPAD_STATE"], "r+") as f:
        fcntl.flock(f, fcntl.LOCK_EX)
        s = json.load(f)
        r = fn(s)
        f.seek(0)
        f.truncate()
        json.dump(s, f)
        return r


def is_(s, name):
    return name in s["variant"].split(",")


def put(key, value):
    return lambda st: st.__setitem__(key, value)


def bump(key, by=1):
    return lambda st: st.__setitem__(key, st[key] + by)


def both(a, b):
    return lambda st: (a(st), b(st))


def last_word(path, key, zero_after=""):
    """The last "key=N" of a tool's output (0 once zero_after's line was printed)."""
    value = 0
    with open(path) as f:
        for line in f:
            if zero_after and zero_after in line:
                return 0
            for w in line.split():
                if w.startswith(key + "="):
                    value = int(w[len(key) + 1:])
    return value


def held_of(s):
    if s["alloc_out"] and os.path.exists(s["alloc_out"]):
        return last_word(s["alloc_out"], "held_bytes", "GPUBENCH_ALLOC_RELEASE"), os.path.getmtime(s["alloc_out"])
    return s["held"], s["activity"]


def wire_of(s):
    if s["wire_out"] and os.path.exists(s["wire_out"]):
        return last_word(s["wire_out"], "wired_bytes", "GPUBENCH_WIRE_RELEASE")
    return s["wire"]


def purge(s, texture=True):
    """A purge: the desktop's 64 MiB volatile BO (back a second later) and, unless texture is False, the test's volatile texture
    (tex_purges +1: what its own process reads as Empty)."""
    if not is_(s, "no-reclaimed"):
        s["purged"] += volatile_now(s) if texture else TEX
        if texture and s["volatile"] > 0:
            s["tex_purges"] += 1
    s["last_purge"] = time.time()


def noted():
    """The state after a reading made the kernel's notes (figures: the level against the hogs' bytes, the wire's shortage)."""
    def go(st):
        figures(st)
        return st
    return update(go)


def volatile_now(s):
    # a 64 MiB volatile BO of the desktop is back a second after every purge (a real idle row is never at 0 for long)
    return s["volatile"] + (0 if time.time() - s["last_purge"] < 1.0 else TEX)


def shortage_due(s, wire):
    """The wiring thread met the shortage: the kernel notes it, the handlers run (they purge and park), the pages come."""
    if not is_(s, "no-shortage") and wire >= s["shortage_at"] and not s["shortages"]:
        s["shortages"] += 1
        s["passes"] += 1
        s["calls"] += 3
        s["parked"], s["parked_at"] = True, time.time()
        purge(s)


def hog_bytes(s):
    return sum(s["hogs"].values())


def level_due(s):
    """The kernel's level against what the hogs hold. A change is noted once: changes +1, a `levels` and an `events` entry, and
    from a level the pressure pass (passes +1, calls +3): the cache step's purge, then the background step's park."""
    hog = hog_bytes(s)
    want = 0
    if not is_(s, "level-stuck"):
        want = 3 if hog >= HOG_CRIT_MB * MB else 0 if is_(s, "level-jump") else 1 if hog >= HOG_WARN_MB * MB else 0
    now = time.time()
    if want != s["level"]:
        was = s["level"]
        s["level"] = want
        s["levels"].append({0: "normal", 1: "warn"}.get(want, "critical"))
        s["events"].append([round(now % 10000, 1), want, hog])
        s["changes"] += 1
        if want >= 1:
            s["passes"] += 1
            s["calls"] += 3
            s["parked"], s["parked_at"] = True, now   # the warning level parks a connection quiet for a second
            if is_(s, "cache-late"):
                if not s["cache_due"]:
                    s["cache_due"] = now + CACHE_LATE_S
            else:   # purge-on-release: the desktop's BO now, the texture when the level is 0 again
                purge(s, texture=not is_(s, "purge-on-release"))
        elif was >= 1 and is_(s, "purge-on-release"):
            purge(s)
    if s["cache_due"] and now >= s["cache_due"] and s.get("parked_seen"):
        s["cache_due"] = 0.0
        if not is_(s, "no-reclaimed"):
            purge(s)


def figures(s):
    held, activity = held_of(s)
    wire = wire_of(s)
    shortage_due(s, wire)
    level_due(s)
    s["held_max"] = max(s["held_max"], held)
    quiet = 1.0 if s["level"] >= 1 else s["quiet_s"]   # the kernel's rule: 10 s of quiet at the normal level, 1 s from warning
    if is_(s, "no-park") or (is_(s, "no-background") and s["level"] >= 1):
        parked = 0
    elif time.time() - activity > quiet or (s["parked"] and s["parked_at"] > activity):
        parked = held
    else:
        parked = 0
    active = held - parked
    s["peak"] = max(s["peak"], active)
    wired = 3500 * MB + (s["held_max"] if is_(s, "wired-stays") else active) + wire
    return {"held": held, "parked": parked, "active": active, "volatile": volatile_now(s), "wired": wired,
            "free": max(0, 2048 * MB - active - wire - hog_bytes(s))}


def sysctl_value(s, name):
    if name == "hw.pagesize":
        return "4096"
    if name == "hw.memsize":
        return str(15 * GIB)
    if name.startswith("machdep.piano_vm_pressure_"):
        if os.environ.get("FAKEPAD_NO_LEVEL"):   # a kernel without the pressure ledger's OIDs
            return None
        figures(s)   # a reading is where the real allocator's shortage is noted
        column = name[len("machdep.piano_vm_pressure_"):]
        return str(s[column]) if column in ("level", "changes", "shortages", "passes", "calls") else None
    if name == "machdep.piano_mem":
        if is_(s, "no-ledger"):
            return None
        f = figures(s)
        if s["level"] >= 1 and f["parked"] > 0:
            s["parked_seen"] = True
        arena = 0 if (s["level"] >= 1 or s["shortages"]) else 684 * MB   # the video arena: the CACHE step hands it back
        row = ("client=%s reserved-va=0 backed=%d active=%d parked=%d volatile=%d held=0 tables=0 contiguous=0 peak-active=%d "
               "refused-iova=%d refused-memory=%d reclaimed=%d top=%s:%d")
        return "\n".join([row % ("gpu", 0, f["active"], f["parked"], f["volatile"], s["peak"], s["refused_iova"], s["refused_memory"],
                                 s["purged"], s["ws"], f["held"]),
                          row % ("video", arena, 0, 0, 0, 0, 0, 0, 0, "0", 0),
                          row % ("camera", 0, 16 * MB, 0, 0, 0, 0, 0, 0, "300", 16 * MB)])
    if name == "machdep.piano_gpu_paged":
        if is_(s, "no-ledger"):
            return None
        f = figures(s)
        hist = "h=0,0,0,0,0,0,0,0"
        return "\n".join(["owned-parked=%d owned-volatile=%d purged=%d owned-unmapped=%d owned-mapped=0 imports=353746944 charged=%dM ownership-fails=0"
                          % (f["parked"], f["volatile"], s["purged"], f["held"], f["held"] // MB),
                          "alloc contig kib=0 fails=0 fail-kib=0 n=0 us=0 max=0 %s backed=0" % hist,
                          "alloc user kib=%d fails=%d fail-kib=0 n=0 us=0 max=0 %s backed=0" % (f["held"] // 1024, s["boalloc_fails"], hist),
                          "pa-refusals managed=0 unmanaged=0"])
    return None


def do_sysctl(s, argv):
    bare = "-n" in argv
    out = []
    for name in [a for a in argv if not a.startswith("-")]:
        v = sysctl_value(s, name)
        if v is None:
            sys.stderr.write("sysctl: unknown oid '%s'\n" % name)
            return 1
        out.append(v if bare else "%s: %s" % (name, v))
    print("\n".join(out))
    return 0


def do_vm_stat(s, argv):
    f = figures(s)
    print("Mach Virtual Memory Statistics: (page size of 4096 bytes)")
    print("Pages free: %d." % (f["free"] // 4096))
    print("Pages active: 997468.")
    print("Pages inactive: 2437946.")
    print("Pages wired down: %d." % (f["wired"] // 4096))
    return 0


def running(pid):
    try:
        os.kill(int(pid), 0)
    except (OSError, ValueError):
        return False
    return True


def do_pgrep(s, argv):
    if "WindowServer" in argv:
        s["ws_reads"] += 1
        print("5252" if is_(s, "ws-restart") and s["ws_reads"] > 1 else s["ws"])
        return 0
    if "piano-anonhog" in argv:   # the hogs of this pad that still run
        pids = [p for p in sorted(s["hogs"]) if running(p)]
        for p in pids:
            print(p)
        return 0 if pids else 1
    return 1


def do_log(s, argv):
    if not s["log_ok"]:
        sys.stderr.write("log: could not open the log store\n")
        return 1
    since = argv[argv.index("--start") + 1] if "--start" in argv else ""
    pred = " ".join(argv)
    if "call failed" in pred and s["callfailed_at"] and since <= s["callfailed_at"]:
        print("2026-12-10 12:00:00.000 Df kernel: PianoA830: gpu call failed: PianoGpuBench[4242] slot 0 BoMap -> 0xe00002d2")
    if "clients" in pred:
        print("kernel: clients 3 (peak 4, refused for want of a slot 0): 0:WindowServer 410M 1:PianoGpuBench %dM" % (figures(s)["held"] // MB))
    if "memorystatus" in pred and any(e[1] >= 3 for e in s["events"]):   # the kernel's kill at the critical level
        print("2026-12-10 12:00:00.000 Df kernel: memorystatus: killing_idle_process pid 777 [com.apple.idled] (idle exit, 8.0s)")
    return 0


def do_anonhog(s, argv):
    """piano-anonhog, with the real tool's lines and signals: a step a second up to the cap; SIGUSR1 holds for --hold-seconds (a
    second one begins the hold again); SIGTERM ends it (rc 2), its own alarm ends it (rc 3), a dead parent is left (rc 5).
    hog-blind sees neither its parent nor its alarm. Nothing is allocated: the state's `hogs` carries what each hog holds."""
    step = int(opt(argv, "--step-mib", "1024")) * MB
    cap = int(opt(argv, "--cap-mib", "0")) * MB
    hold_s = float(opt(argv, "--hold-seconds", "120"))
    max_s = int(opt(argv, "--max-seconds", "0"))
    if step <= 0 or cap <= 0:
        sys.stderr.write("usage: piano-anonhog [--step-mib N] --cap-mib M [--hold-seconds H] [--max-seconds T]\n")
        return 1
    blind = is_(s, "hog-blind")
    me, parent = str(os.getpid()), os.getppid()
    flags = {"usr1": 0, "stop": 0, "alarm": 0}
    signal.signal(signal.SIGUSR1, lambda *_: flags.__setitem__("usr1", flags["usr1"] + 1))
    for sig in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
        signal.signal(sig, lambda *_: flags.__setitem__("stop", 1))
    signal.signal(signal.SIGALRM, lambda *_: flags.__setitem__("alarm", 1))
    if max_s:
        signal.alarm(max_s)
    began = time.time()

    def gone():   # the tool's own reasons to leave: its alarm, or its parent (neither for hog-blind)
        return not blind and (flags["alarm"] or os.getppid() != parent)

    def left():   # ... and the signals that end it
        return flags["stop"] or gone()

    def ms():
        return int((time.time() - began) * 1000)

    def hold(value):
        return update(lambda st: st["hogs"].__setitem__(me, value))

    held = k = rc = 0
    update(lambda st: st["hogs"].__setitem__(me, 0))
    try:
        print("ANONHOG start pid=%d cap_bytes=%d step_bytes=%d hold_seconds=%d max_seconds=%d pagesize=4096"
              % (os.getpid(), cap, step, int(hold_s), max_s), flush=True)
        while held < cap and not flags["usr1"] and not left():
            t0 = time.monotonic()
            want, done = min(step, cap - held), 0
            while done < want and not flags["usr1"] and not left():   # wall-clock paced slices: stops within a slice of a signal
                rem = HOG_STEP_S - (time.monotonic() - t0)
                if rem > 0:
                    time.sleep(min(HOG_STEP_S / 20, rem))
                frac = min(1.0, (time.monotonic() - t0) / HOG_STEP_S)
                done = want if frac >= 1.0 else int(want * frac)
                hold(held + done)
            held += done
            hold(held)
            if flags["usr1"] or left():
                break
            k += 1
            print("ANONHOG step=%d bytes=%d ms=%d step_ms=%d" % (k, held, ms(), int((time.monotonic() - t0) * 1000)), flush=True)
        orphaned = not blind and os.getppid() != parent
        if not left():   # SIGUSR1 during the climb, or the cap: the hold
            print("ANONHOG %s bytes=%d ms=%d hold_seconds=%d" % ("usr1" if flags["usr1"] else "cap", held, ms(), int(hold_s)),
                  flush=True)
            until, seen = time.time() + hold_s, flags["usr1"]
            while not left() and time.time() < until:
                if flags["usr1"] != seen:
                    seen, until = flags["usr1"], time.time() + hold_s
                    print("ANONHOG rehold ms=%d hold_seconds=%d" % (ms(), int(hold_s)), flush=True)
                time.sleep(0.05)
            orphaned = not blind and os.getppid() != parent
            print("ANONHOG hold-end ms=%d" % ms(), flush=True)
        timed_out = flags["alarm"] and not blind
        rc = 3 if timed_out else 5 if orphaned else 2 if flags["stop"] else 0
        if rc:
            print("ANONHOG %s bytes=%d ms=%d" % ("timeout" if timed_out else "orphan" if orphaned else "term", held, ms()),
                  flush=True)
        hold(0)   # munmap
        print("ANONHOG free bytes=%d ms=%d" % (held, ms()), flush=True)
        print("ANONHOG_END rc=%d" % rc, flush=True)
        return rc
    finally:
        update(lambda st: st["hogs"].pop(me, None))


class Out:
    def __init__(self, path):
        self.f = open(path, "w")

    def put(self, line):
        self.f.write(line + "\n")
        self.f.flush()
        print(line)


def opt(argv, name, default=None):
    return argv[argv.index(name) + 1] if name in argv else default


def do_gpubench(s, argv):
    if os.environ.get("FAKEPAD_OLD"):
        print('GPUBENCH_START mode=none version=1.0 device="Test GPU" shaders=none pid=1')
        print("GPUBENCH_USAGE_ERROR unknown argument " + argv[0])
        print("GPUBENCH_END rc=1")
        return 1
    at = argv.index("--alloc-climb") if "--alloc-climb" in argv else -1
    if at >= 0 and argv[at + 1:at + 3] == ["2", "1"]:   # the runner's probe of the binary (STEP_GB above MAX_GB: a usage error)
        print('GPUBENCH_START mode=alloc-climb version=1.1 device="Test GPU" shaders=none pid=1')
        print("GPUBENCH_USAGE_ERROR --alloc-climb: STEP_GB must not exceed MAX_GB")
        print("GPUBENCH_END rc=1")
        return 1
    o = Out(opt(argv, "--out", "/dev/null"))
    seen = {"usr1": 0, "end": 0}
    signal.signal(signal.SIGUSR1, lambda *_: seen.__setitem__("usr1", seen["usr1"] + 1))
    for sig in (signal.SIGTERM, signal.SIGINT, signal.SIGUSR2):
        signal.signal(sig, lambda *_: seen.__setitem__("end", 1))
    if is_(s, "deadlock"):
        signal.signal(signal.SIGTERM, signal.SIG_IGN)
    o.put('GPUBENCH_START mode=alloc-climb version=1.1 device="Test GPU" shaders=none pid=%d' % os.getpid())
    if "--wire-hold" in argv:
        return wire(s, argv, o, seen)
    if "--purgeable-test" in argv:
        return purgeable(s, argv, o, seen)
    return climb(s, argv, o, seen)


def nap(seconds, seen):
    end = time.time() + seconds
    while time.time() < end and not seen["end"]:
        time.sleep(min(0.05, max(0.0, end - time.time())))


def activity():
    return put("activity", time.time())


def climb(s, argv, o, seen):
    step, top = (int(float(v) * GIB) for v in argv[argv.index("--alloc-climb") + 1:argv.index("--alloc-climb") + 3])
    delay = float(opt(argv, "--step-delay", "2"))
    chunks = max(1, step // (64 * MB))
    o.put("GPUBENCH_ALLOC_CONFIG step_bytes=%d max_bytes=%d chunk_bytes=%d touch_bytes=%d step_delay=%.2f touch_timeout=60.0"
          % (step, top, 64 * MB, 4 * MB, delay))
    held = k = 0
    hold = False
    refused = is_(s, "refused") and top > 2 * GIB
    while held < top and not seen["end"]:
        if seen["usr1"] and not hold:
            seen["usr1"] -= 1
            hold = True
            o.put("GPUBENCH_ALLOC_HOLD step=%d held_bytes=%d" % (k, held))
        while hold and not seen["end"]:
            if seen["usr1"]:
                seen["usr1"] -= 1
                hold = False
                if is_(s, "callfailed"):   # the resume's write fails on the kernel's side
                    update(put("callfailed_at", time.strftime("%Y-%m-%d %H:%M:%S")))
                update(activity())
                o.put("GPUBENCH_ALLOC_RESUME step=%d held_bytes=%d touch=ok ms=1.0" % (k, held))
            time.sleep(0.05)
        if seen["end"]:
            break
        k += 1
        want = min(step, top - held)
        if refused and held >= 2 * GIB:
            update(both(both(bump("refused_memory"), bump("boalloc_fails")), activity()))
            o.put("GPUBENCH_ALLOC_STEP step=%d step_bytes=%d held_bytes=%d chunks=0 alloc=refused why=\"nil\" alloc_ms=0.1 touch=ok ms=1.0"
                  % (k, want, held))
            break
        held += want
        update(both(put("held", held), activity()))
        time.sleep(0.2)
        o.put("GPUBENCH_ALLOC_STEP step=%d step_bytes=%d held_bytes=%d chunks=%d alloc=ok alloc_ms=200.0 touch=ok ms=201.0"
              % (k, want, held, chunks))
        nap(delay, seen)
    complete = held >= top or (refused and held >= 2 * GIB and not seen["end"])
    if complete:
        o.put("GPUBENCH_ALLOC_TOP held_bytes=%d steps=%d refused_step=%d ceiling_bytes=%d" % (held, k, k if refused and held >= 2 * GIB and held < top else 0, held))
        while not seen["end"]:
            if seen["usr1"]:
                seen["usr1"] -= 1
                update(activity())
                o.put("GPUBENCH_ALLOC_TOUCH step=top held_bytes=%d touch=ok ms=1.0" % held)
            time.sleep(0.05)
    else:
        o.put("GPUBENCH_ALLOC_CUT held_bytes=%d steps=%d refused_step=0 why=signal" % (held, k))
    update(put("held", 0))
    o.put("GPUBENCH_ALLOC_RELEASE held_bytes=%d ms=1.0" % held)
    o.put("GPUBENCH_ALLOC_SUMMARY {}")
    o.put("GPUBENCH_END rc=%d" % (0 if complete and held >= top else 4 if complete else 143))
    return 0


def purgeable(s, argv, o, seen):
    wait = float(opt(argv, "--wait", "60"))
    o.put("GPUBENCH_PURGEABLE_CONFIG bytes=%d wait=%.1f" % (TEX, wait))
    o.put("GPUBENCH_PURGEABLE phase=filled bytes=%d write=ok read=ok" % TEX)
    update(bump("volatile", TEX))
    try:
        o.put("GPUBENCH_PURGEABLE phase=marked bytes=%d state=volatile tries=1" % TEX)
        t0 = noted()["tex_purges"]
        end = time.time() + wait
        while not seen["end"] and time.time() < end:
            if not is_(s, "purge-stuck") and noted()["tex_purges"] > t0:
                break
            time.sleep(0.2)
        emptied = not is_(s, "purge-stuck") and noted()["tex_purges"] > t0
        state = "empty" if emptied else "volatile"
        o.put("GPUBENCH_PURGEABLE state=%s wait_s=%.1f polls=1" % (state, wait))
        o.put("GPUBENCH_PURGEABLE refill=ok read=ok prev=%s" % state)
        o.put("GPUBENCH_END rc=%d" % (0 if emptied else 143 if seen["end"] else 4))
        return 0
    finally:
        update(bump("volatile", -TEX))


def wire(s, argv, o, seen):
    top = int(opt(argv, "--wire-hold")) * MB
    o.put("GPUBENCH_WIRE_CONFIG max_bytes=%d chunk_bytes=%d page_bytes=4096" % (top, 64 * MB))
    wired = 0
    while wired < top and not seen["end"]:
        wired += min(64 * MB, top - wired)
        update(lambda st: (put("wire", wired)(st), shortage_due(st, wired)))
        o.put("GPUBENCH_WIRE_STEP step=%d wired_bytes=%d ms=0.5" % (wired // (64 * MB), wired))
        time.sleep(0.3)
    o.put("GPUBENCH_WIRE_TOP wired_bytes=%d blocks=%d refused=0" % (wired, wired // (64 * MB)))
    while not seen["end"]:
        time.sleep(0.05)
    update(put("wire", 0))
    o.put("GPUBENCH_WIRE_RELEASE wired_bytes=%d" % wired)
    o.put("GPUBENCH_END rc=0")
    return 0


READERS = {"sysctl": do_sysctl, "vm_stat": do_vm_stat, "pgrep": do_pgrep, "log": do_log}


def main():
    name = os.path.basename(sys.argv[0])
    for word, run in READERS.items():
        if word in name:
            return update(lambda st: run(st, sys.argv[1:]))
    if "anonhog" in name:
        return do_anonhog(load(), sys.argv[1:])
    if "gpubench" in name:
        return do_gpubench(load(), sys.argv[1:])
    sys.stderr.write("fakepad: unknown shim %s\n" % name)
    return 2


if __name__ == "__main__":
    sys.exit(main())
