#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Judge an `ane_sweep nets` log against the same sweep on a Mac's real engine.

usage: judge_sweep.py SWEEP.txt MAC-ENGINE.txt [--planes OURS MAC] [HELPER-LOG...]     exit status 0: nothing wrong, nothing unproven
       judge_sweep.py --vision VISION.txt MAC-VISION.txt [TEXT]          exit status 0: every request answers as on the Mac
       judge_sweep.py --known-negatives MAC                              exit status 0: every fault made on purpose is found

Even Apple's engine does not equal Apple's CPU runtime on every network (rounding, and a few layers the two pad
differently), so a "differs" line is wrong only when it is further from the CPU result than Apple's engine is:
cosine lower by more than 0.02 for either input pattern, or a largest difference above 3 x Apple's + 0.01.
A refused, failed, crashed or timed-out network is wrong unless Apple's engine does no better, or the refusal is one of the
NAMED ones: kinds of program the helper does not serve and says so when the program is made. The reason is in the client's
error with the simulation; a client on the tablet does not get it, so there it is read from the helper's log (route= lines).

A network with two-plane pictures has no CPU result: its outputs are compared with what a Mac's engine gave for the same
pictures (planes_in= has to be equal; planes_out= equal means the same bytes, else the files of the two --planes folders
decide). The mark, in 8-bit steps, for every plane under every input pattern: mean difference <= 0.10, largest <= 4.
It was set before any result of the helper was seen. Apple's engine gives the same bytes at every run; the noise to allow is
half precision against single: for the one enhancer with float outputs (96p) at most 0.54 of a step between Apple's engine and
Apple's CPU runtime. The smallest mean difference of a fault made on purpose on the Mac's planes: chroma scaled by 255/256
0.13, everything else 0.5 (one row off 2.6, Cb and Cr swapped 32).
--vision: two `ane_sweep vision` logs. A request that has a result on the Mac needs one here with the same words and with
every number within 0.03 or 2 % of the Mac's, whichever is more (boxes and scores are 0..1; set before any helper's result was
seen); with TEXT only the requests that contain it. One the Mac does not offer, or that fails there, is not judged.
Served and with nothing to compare it with is UNPROVEN: it counts as not passed."""
import collections
import glob
import multiprocessing
import os
import re
import sys

STOPPED = ("refused", "failed", "crash", "timeout")
MEAN, LARGEST = 0.10, 4
NAMED = ((r"picture planes", "pixel-plane inputs or outputs"),
         (r"a program of \d+ networks", "a program of several networks"),
         (r"element type U?Int8", "8-bit outputs"),
         (r"Missing weights path|no compiled program on disk|no compiler input", "compiled ahead of time, no network to read"))


def plain(path):
    return re.sub(r"^.*?(?=/?System/)", "", path).lstrip("/").replace("/Versions/A/", "/").replace("/Versions/Current/", "/")


def reasons(paths):
    out = {}
    for p in paths:
        for line in open(p, errors="replace"):
            m = re.match(r"route=refused .* source=(\S+) reason=(.*)", line)
            if m:
                out[re.sub(r"/model\.espresso\.net$", "", plain(m.group(1)))] = m.group(2)
    return out


def read(path):
    rows = {}
    for line in open(path, errors="replace"):
        if line.startswith("net "):
            name = re.sub(r"^.*?(?=/?System/)", "", line.split()[1]).lstrip("/")
            rows[name] = dict(re.findall(r" (verdict|engine|loads|cos|max_diff|worst|planes_in|planes_out)=(\S+)", line))
            why = re.search(r"(?:create refused|compile \(\w+\) failed): ([^\"]*\"[^\"]*\"[^\"]*|[^\"]*)", line)
            rows[name]["why"] = why.group(1).strip()[:160] if why else ""
    return rows


def pair(row, key):
    try:
        return [float(v) for v in row.get(key, "").split("/")]
    except ValueError:
        return []


def named(row):
    return next((kind for pattern, kind in NAMED if re.search(pattern, row["why"])), None)


# ---- Vision and the like

NUMBER = re.compile(r"-?\d+(?:\.\d+)?")


def answers(path):
    """(request, asked revision) -> (rc, result, error)"""
    out = {}
    with open(path, errors="replace") as f:
        lines = f.readlines()
    for line in lines:
        m = re.match(r'vision (\S+) revision=(\S+) group=\S+ rc=(\S+) result="(.*?)"(?= \w+=)(?: error="(.*?)"(?= \w+=))?', line)
        if m:
            out[m.group(1), m.group(2)] = (m.group(3), m.group(4), m.group(5) or "")
    return out


def same_answer(ours, mac):
    if NUMBER.sub("#", ours) != NUMBER.sub("#", mac):
        return False
    return all(abs(a - b) <= max(0.03, 0.02 * abs(b)) for a, b in zip(map(float, NUMBER.findall(ours)), map(float, NUMBER.findall(mac))))


def vision(ours, mac, text=""):
    ours, mac, bad, judged = answers(ours), answers(mac), 0, 0
    for key, (rc, result, _) in mac.items():
        if rc != "ok" or text not in key[0]:
            continue
        judged += 1
        got = ours.get(key, ("absent", "", ""))
        good = got[0] == "ok" and same_answer(got[1], result)
        bad += not good
        print("%s %s %s | ours %s %s %s | Mac %s" % ("ok   " if good else "WRONG", key[0], key[1], got[0], got[1], got[2][:200], result))
    print("summary vision judged=%d wrong=%d" % (judged, bad))
    return 1 if bad or not judged else 0


# ---- pictures

def steps(a, b):
    """Mean and largest difference of two planes of bytes."""
    far = collections.Counter()
    for (x, y), n in collections.Counter(zip(a, b)).items():
        far[abs(x - y)] += n
    return sum(k * n for k, n in far.items()) / max(1, len(a)), max(far, default=0)


def within(mean, largest):
    return mean <= MEAN and largest <= LARGEST


def folder(root, name):
    """The folder ane_sweep made for a network under its --planes folder."""
    path, _, config = name.partition("|")
    path = re.sub(r"^.*?System/Library/", "", path).replace("/Versions/A/", "/")
    return os.path.join(root, path.replace("/", "_") + "@" + (config or "default"))


def compare(task):
    """Both folders of one network: (name, problem or "", worst mean, worst largest, where)."""
    name, ours, mac = task
    want = {os.path.basename(f) for f in glob.glob(glob.escape(mac) + "/*.*")}
    have = {os.path.basename(f) for f in glob.glob(glob.escape(ours) + "/*.*")}
    if not want or want != have:
        return name, "not the same outputs in the two folders", 0, 0, ""
    worst = (0.0, 0, "")
    good = True
    for f in sorted(want):
        a, b = (open(os.path.join(d, f), "rb").read() for d in (ours, mac))
        if not f.endswith(".u8"):
            return name, "outputs that are no pictures", 0, 0, ""
        if len(a) != len(b):
            return name, "%s has another size" % f, 0, 0, ""
        mean, largest = (0.0, 0) if a == b else steps(a, b)
        good = good and within(mean, largest)
        worst = max(worst, (mean, largest, f), key=lambda w: (w[0] / MEAN, w[1])) if a != b else worst
        worst = (worst[0], max(worst[1], largest), worst[2])
    return (name, "" if good else "WRONG: other pictures than Apple's engine") + worst


def pictures(ours, mac, folders):
    """name -> (what judge() says, detail) for every network without a CPU result that both sides ran on the engine."""
    out, tasks = {}, []
    for name, row in ours.items():
        ref = mac.get(name)
        if row.get("verdict") != "no-reference" or row.get("planes_out", "-") == "-" or not ref or ref.get("planes_out", "-") == "-":
            continue
        if row["planes_in"] != ref["planes_in"]:
            out[name] = "UNPROVEN: the inputs were not the Mac's", ""
        elif row["planes_out"] == ref["planes_out"]:
            out[name] = "ok (the same pictures as Apple's engine)", "mean=0 largest=0"
        elif folders:
            tasks.append((name, folder(folders[0], name), folder(folders[1], name)))
        else:
            out[name] = "UNPROVEN: other bytes than Apple's engine, and no --planes", ""
    if tasks:
        with multiprocessing.Pool(min(8, os.cpu_count() or 1)) as pool:
            for name, problem, mean, largest, where in pool.imap_unordered(compare, tasks):
                said = problem if problem.startswith("WRONG") else "UNPROVEN: " + problem if problem else "ok (Apple's pictures within the mark)"
                out[name] = said, "mean=%.4f largest=%d in %s" % (mean, largest, where)
    return out


def faults(plane, width, chroma):
    """What a mistake in the helper would make of a plane."""
    def through(f):
        return plane.translate(bytes(max(0, min(255, int(f(v) + 0.5))) for v in range(256)))
    out = {"one row off": plane[width:] + plane[:width], "scaled by 255/256": through(lambda v: v * 255 / 256),
           "scaled from the video range": through(lambda v: (v - 16) * 255 / 219), "one step up": through(lambda v: v + 1)}
    if chroma:
        swapped = bytearray(len(plane))
        swapped[0::2], swapped[1::2] = plane[1::2], plane[0::2]
        out["Cb and Cr swapped"] = bytes(swapped)
    return out


def missed(path):
    """Of one network's folder: the faults that the mark lets pass, in all planes of a kind under all patterns; the smallest mean."""
    found, smallest = {}, {}
    for f in glob.glob(glob.escape(path) + "/*.u8"):
        plane, chroma = open(f, "rb").read(), ".uv." in f
        for kind, bad in faults(plane, int(re.search(r"\.(\d+)x\d+\.u8$", f).group(1)), chroma).items():
            key = kind + (" (chroma)" if chroma else " (luma)")
            mean, largest = steps(plane, bad)
            found[key] = found.get(key, False) or not within(mean, largest)
            smallest[key] = max(smallest.get(key, 0), mean)
    return path, [k for k, ok in found.items() if not ok], smallest


def known_negatives(root):
    folders, bad, low = [d for d in sorted(glob.glob(root + "/*")) if glob.glob(glob.escape(d) + "/*.u8")], 0, {}
    with multiprocessing.Pool(min(8, os.cpu_count() or 1)) as pool:
        for path, passed, smallest in pool.imap_unordered(missed, folders, chunksize=1):
            bad += bool(passed)
            for k in passed:
                print("MISSED %s: %s" % (os.path.basename(path), k))
            for k, v in smallest.items():
                low[k] = min(low.get(k, 1e9), v)
    for k in sorted(low):
        print("found in every network: %-38s smallest mean difference %.3f" % (k, low[k]))
    print("summary known-negatives networks=%d missed=%d" % (len(folders), bad))
    return 1 if bad or not folders else 0


# ---- the verdict

def judge(row, ref, picture):
    v = row["verdict"]
    if named(row) and (v == "refused" or row["engine"] == "build-failed"):       # refused when it was made, not at a request
        return "refused by name: " + named(row)
    if v in ("same", "no-engine"):
        return "ok"
    if ref is None:
        return "no Mac line"
    if v in STOPPED:
        return "ok (Apple's engine does no better)" if ref["verdict"] in STOPPED else "WRONG: " + v
    if v == "no-reference":                          # the CPU runtime cannot run it: only the engine side says something
        if row["engine"].endswith("failed"):
            if ref["engine"].endswith("failed") or ref["verdict"] in STOPPED:
                return "ok (Apple's engine does no better)"
            return "WRONG: refused (no CPU result either)"
        return picture[0] if picture else "UNPROVEN: no CPU result, and none of a Mac's engine"
    c, d, rc, rd = pair(row, "cos"), pair(row, "max_diff"), pair(ref, "cos"), pair(ref, "max_diff")
    if len(rc) != len(c) or not c:
        return "no Mac numbers"
    good = all(a >= b - 0.02 for a, b in zip(c, rc)) and all(a <= 3 * b + 0.01 for a, b in zip(d, rd))
    return "ok (as near as Apple's engine)" if good else "WRONG: further off than Apple's engine"


def main():
    args, folders = sys.argv[1:], None
    if len(args) == 2 and args[0] == "--known-negatives":
        return known_negatives(args[1])
    if len(args) in (3, 4) and args[0] == "--vision":
        return vision(*args[1:])
    if "--planes" in args:
        at = args.index("--planes")
        folders = args[at + 1:at + 3]
        del args[at:at + 3]
    if len(args) < 2 or (folders is not None and len(folders) != 2):
        print(__doc__, file=sys.stderr)
        return 2
    ours, mac, told = read(args[0]), read(args[1]), reasons(args[2:])
    for name, row in ours.items():
        row["why"] = told.get(re.sub(r"/model\.espresso\.net$", "", plain(name.partition("|")[0])), "") or row["why"]
    seen = pictures(ours, mac, folders)
    count, wrong, unproven, served = collections.Counter(), 0, 0, 0
    for name, row in ours.items():
        said = judge(row, mac.get(name), seen.get(name))
        count[said] += 1
        served += row["verdict"] in ("same", "differs") or (row["verdict"] == "no-reference" and row["engine"] == "ok" and row.get("loads", "0/0") != "0/0")
        wrong += said.startswith("WRONG")
        unproven += said.startswith("UNPROVEN")
        if name in seen:
            print("pictures | %s | %s | %s" % (name, said, seen[name][1]))
        if said.startswith(("WRONG", "UNPROVEN", "no Mac")):
            print("%s | %s | ours cos=%s max=%s | Apple cos=%s max=%s | %s" % (said, name, row.get("cos"), row.get("max_diff"),
                  mac.get(name, {}).get("cos"), mac.get(name, {}).get("max_diff"), row["why"]))
    for said, n in count.most_common():
        print("%4d  %s" % (n, said))
    print("summary judged=%d served=%d refused_by_name=%d wrong=%d unproven=%d" % (len(ours), served,
                                                                                   sum(n for said, n in count.items() if said.startswith("refused by name")), wrong, unproven))
    return 1 if wrong or unproven else 0


if __name__ == "__main__":
    sys.exit(main())
