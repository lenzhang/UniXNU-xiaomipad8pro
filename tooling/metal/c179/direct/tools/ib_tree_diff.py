#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compare two PIANO_PHASE3_HOST_IB_TREE_OUT files (DirectBundleInterposer.cpp dumpIbTree) word for word.

usage: ib_tree_diff.py BEFORE AFTER [--also BEFORE2 ...] [--max-report N]

GPU addresses are canonical before the comparison: the host fake kernel places BOs in the order threads allocate them,
which differs from run to run. A word pair (lo, hi & 0x1ffff) naming a byte of a GPU-mapped BO of the job (the 'J' table)
becomes (the BO's ordinal by first reference in the job, the offset in it); the other bits of hi stay (CP_LOAD_STATE6's
size). Two runs of one build therefore compare equal, and a different BO or offset is still a difference.

Prints "IB-TREE IDENTICAL jobs=J buffers=B words=W" when every job, buffer and word is equal. Otherwise each differing
buffer is decoded into PM4 packets and aligned; every difference is put in a class:
  removed-redundant  a type-4 register write present only in BEFORE whose registers already held the written values at
                     that point of the same buffer (the write changed nothing the GPU reads);
  removed-other      any other packet present only in BEFORE;
  added / changed    a packet only in AFTER, or a packet whose words differ;
  ib-size            a CP_INDIRECT_BUFFER whose size word follows a callee that shrank by removed-redundant writes alone.
Exit 0 when the files are identical or every difference is removed-redundant / ib-size; 1 otherwise.

--also BEFORE2: another run of the BEFORE build. Where the host itself varies from run to run (on the ABI 5 line one
job per CA desktop scene, the frame whose timing differs), a job of AFTER that equals the same job of any BEFORE run
counts as equal; the summary says how many matched only another run. Differences are reported against BEFORE.
"""
import bisect
import difflib
import struct
import sys
from collections import Counter

INDIRECT_BUFFER = {0x3F, 0x57}


def read_jobs(path):
    with open(path, "rb") as file:
        data = file.read()
    jobs, at = [], 0
    while at < len(data):
        tag = data[at:at + 1]
        at += 1
        if tag == b"J":
            job, count, bos = struct.unpack_from("<QII", data, at)
            at += 16
            extents = [struct.unpack_from("<QQ", data, at + 16 * k) for k in range(bos)]
            at += 16 * bos
            jobs.append({"job": job, "buffers": count, "extents": extents, "ibs": []})
        elif tag == b"I":
            depth, iova, dwords = struct.unpack_from("<IQI", data, at)
            at += 16
            mapped = data[at]
            at += 1
            words = ()
            if mapped:
                words = struct.unpack_from("<%dI" % dwords, data, at)
                at += 4 * dwords
            jobs[-1]["ibs"].append((depth, iova, dwords, mapped, words))
        else:
            raise SystemExit("%s: bad record tag %r at %d" % (path, tag, at - 1))
    return jobs


class Canon:
    """Canonical GPU addresses of one job."""

    def __init__(self, extents):
        self.starts = [e[0] for e in extents]
        self.extents = extents
        self.ordinal = {}

    def find(self, address):
        k = bisect.bisect_right(self.starts, address) - 1
        if k < 0:
            return None
        base, size = self.extents[k]
        if address > base + size:
            return None
        return self.ordinal.setdefault(base, len(self.ordinal)), address - base

    def words(self, words):
        out = list(words)
        i = 0
        while i + 1 < len(out):
            lo, hi = out[i], out[i + 1]
            if isinstance(lo, int) and isinstance(hi, int) and hi & 0x1FFFF:
                hit = self.find((hi & 0x1FFFF) << 32 | lo)
                if hit:
                    out[i], out[i + 1] = ("A",) + hit, ("H", hi & ~0x1FFFF)
                    i += 2
                    continue
            i += 1
        return tuple(out)


def packets(words, canon):
    """The buffer's PM4 packets; payload addresses canonical (headers never are)."""
    out, i = [], 0
    while i < len(words):
        header = words[i]
        if header >> 28 == 7:
            count = header & 0x3FFF
            out.append(("pkt7", (header >> 16) & 0x7F, (header,) + canon.words(words[i + 1:i + 1 + count])))
            i += 1 + count
        elif header >> 28 == 4:
            count = header & 0x7F
            out.append(("pkt4", (header >> 8) & 0x7FFFF, (header,) + canon.words(words[i + 1:i + 1 + count])))
            i += 1 + count
        else:
            out.append(("word", 0, (header,)))
            i += 1
    return out


def register_file_before(pk, upto):
    regs = {}
    for kind, base, words in pk[:upto]:
        if kind == "pkt4":
            for k, value in enumerate(words[1:]):
                regs[base + k] = value
    return regs


def compare_ib(pb, pa, classes, examples, limit):
    matcher = difflib.SequenceMatcher(a=pb, b=pa, autojunk=False)
    clean = True
    for op, i1, i2, j1, j2 in matcher.get_opcodes():
        if op == "equal":
            continue
        if op == "delete":
            for k in range(i1, i2):
                kind, base, words = pb[k]
                regs = register_file_before(pb, k)
                if kind == "pkt4" and all(regs.get(base + n) == v for n, v in enumerate(words[1:])):
                    key = "removed-redundant reg=0x%05x n=%d" % (base, len(words) - 1)
                else:
                    key = "removed-other %s 0x%x" % (kind, base)
                    clean = False
                classes[key] += 1
        elif op == "replace" and all(pb[k][0] == "pkt7" and pb[k][1] in INDIRECT_BUFFER for k in range(i1, i2)) and \
                all(pa[k][0] == "pkt7" and pa[k][1] in INDIRECT_BUFFER for k in range(j1, j2)) and i2 - i1 == j2 - j1:
            classes["ib-size"] += i2 - i1
        else:
            clean = False
            key = "%s before=%s after=%s" % (op, [(p[0], hex(p[1])) for p in pb[i1:i2]][:4],
                                             [(p[0], hex(p[1])) for p in pa[j1:j2]][:4])
            classes[key] += 1
            if len(examples) < limit:
                examples.append(key)
    return clean


def main():
    args = sys.argv[1:]
    limit = 20
    if "--max-report" in args:
        k = args.index("--max-report")
        limit = int(args[k + 1])
        del args[k:k + 2]
    others = []
    while "--also" in args:
        k = args.index("--also")
        others.append(read_jobs(args[k + 1]))
        del args[k:k + 2]
    if len(args) != 2:
        raise SystemExit(__doc__)
    a, b = read_jobs(args[0]), read_jobs(args[1])
    if len(a) != len(b) or any(len(o) != len(a) for o in others):
        print("IB-TREE DIFFERENT job count before=%d after=%d%s" % (len(a), len(b),
              "".join(" also=%d" % len(o) for o in others)))
        return 1

    def canonical(job):
        canon = Canon(job["extents"])
        return [(d, canon.find(v) or v, n, m, packets(w, canon)) for d, v, n, m, w in job["ibs"]]

    matched_other = 0
    classes, examples = Counter(), []
    clean = True
    total_words = total_ibs = 0
    words_before = words_after = 0
    for k, (ja, jb) in enumerate(zip(a, b)):
        ja["ibs"], jb["ibs"] = canonical(ja), canonical(jb)
        if ja["ibs"] != jb["ibs"] and any(canonical(o[k]) == jb["ibs"] for o in others):
            matched_other += 1
            for ib in jb["ibs"]:
                total_ibs += 1
                total_words += ib[2]
                words_before += ib[2]
                words_after += ib[2]
            continue
        if len(ja["ibs"]) != len(jb["ibs"]):
            print("IB-TREE DIFFERENT job %d buffer count before=%d after=%d" % (ja["job"], len(ja["ibs"]),
                                                                                len(jb["ibs"])))
            return 1
        for ia, ib in zip(ja["ibs"], jb["ibs"]):
            total_ibs += 1
            total_words += ia[2]
            words_before += ia[2]
            words_after += ib[2]
            if ia == ib:
                continue
            if ia[0] != ib[0] or ia[3] != ib[3]:
                print("IB-TREE DIFFERENT job %d: buffer depth or mapping differs" % ja["job"])
                return 1
            if ia[1] != ib[1]:
                classes["iova"] += 1
            clean &= compare_ib(ia[4], ib[4], classes, examples, limit)
    if not classes:
        print("IB-TREE IDENTICAL jobs=%d buffers=%d words=%d%s" % (
            len(a), total_ibs, total_words, " (%d jobs equal to another BEFORE run)" % matched_other if others else ""))
        return 0
    state = "REDUNDANT-ONLY" if clean and "iova" not in classes else "DIFFERENT"
    print("IB-TREE %s jobs=%d buffers=%d words before=%d after=%d" % (state, len(a), total_ibs, words_before,
                                                                    words_after))
    for key, count in classes.most_common():
        print("  %6d  %s" % (count, key))
    for line in examples:
        print("  example: %s" % line)
    return 0 if state == "REDUNDANT-ONLY" else 1


if __name__ == "__main__":
    sys.exit(main())
