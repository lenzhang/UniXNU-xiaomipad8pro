#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Leo Zhang.
"""The driver memory policy's lint (rules M2 and M9 of the system memory policy).

XNU makes an IOBufferMemoryDescriptor physically contiguous when its alignment is above the page size, whether the caller
asked for contiguous memory or not (iokit/Kernel/IOLib.cpp, IOKernelAllocateWithPhysicalRestrict: contiguous = (contiguous &&
size > page_size) || (alignment > page_size)). Our kernel's page size is 4 KiB, so `inTaskWithOptions(..., 16384)` is a
contiguous allocation of the whole buffer. A contiguous run of hundreds of MiB cannot be guaranteed after uptime.

The rules, over package/ (tests and host simulators excluded):
  R1  inTaskWithOptions with an alignment above 4096 and without kIOMemoryPhysicallyContiguous: contiguous by accident.
      FAIL unless the site is waived in the baseline with the gap that will remove it.
  R2  a contiguous allocation (the flag, or a physical mask whose low zero bits ask for more than a page) must carry a
      `PIANOMEM-CONTIG: <the hardware reason>` comment on its line or one of the two lines above it, or be counted in the baseline. The baseline
      pins the count per file: a new contiguous site fails until it is reviewed and the baseline is updated.
  R3  an allocation of at least 64 KiB with a literal size is listed (the inventory), never failed.

Usage:  check-driver-memory.py [--root REPO] [--baseline FILE] [--list] [--write-baseline] [--self-test]
"""
import argparse
import json
import re
import sys
from pathlib import Path

PAGE = 4096
FACTORIES = ("inTaskWithOptions", "inTaskWithPhysicalMask")
CALL = re.compile(r"IOBufferMemoryDescriptor::(inTaskWithOptions|inTaskWithPhysicalMask)\s*\(")
SKIP_PARTS = ("/tests/", "/Test/", "/hostsim/", "/third_party/")
SKIP_NAMES = ("_host.", "Fixture")
SUFFIXES = (".cpp", ".h", ".c", ".mm")


def strip_comments(text):
    """Blank out comments, keeping every newline and every offset."""
    out = []
    i, n = 0, len(text)
    while i < n:
        two = text[i:i + 2]
        if two == "//":
            j = text.find("\n", i)
            j = n if j < 0 else j
            out.append(" " * (j - i))
            i = j
        elif two == "/*":
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append("".join("\n" if c == "\n" else " " for c in text[i:j]))
            i = j
        elif text[i] == '"':
            j = i + 1
            while j < n and text[j] != '"':
                j += 2 if text[j] == "\\" else 1
            j = min(j + 1, n)
            out.append(text[i:j])
            i = j
        else:
            out.append(text[i])
            i += 1
    return "".join(out)


def call_args(code, start):
    """The top-level arguments of the call whose '(' is at start - 1, and the offset after its ')'."""
    depth, args, cur, i = 1, [], [], start
    while i < len(code) and depth:
        c = code[i]
        if c in "([{":
            depth += 1
        elif c in ")]}":
            depth -= 1
            if not depth:
                break
        if c == "," and depth == 1:
            args.append("".join(cur).strip())
            cur = []
        else:
            cur.append(c)
        i += 1
    if depth:
        return None, i
    args.append("".join(cur).strip())
    return args, i + 1


def number(expr, consts=None):
    """The value of a simple integer expression (literals, <<, *, +, -, |, parentheses, a known constant), else None."""
    e = re.sub(r"\b(u?int(8|16|32|64)_t|size_t|vm_size_t|IOByteCount|mach_vm_size_t)\s*\(", "(", expr)
    e = re.sub(r"static_cast<[^>]+>\s*\(", "(", e)
    e = re.sub(r"\b(0[xX][0-9a-fA-F]+|\d+)(?:[uU]?[lL]{0,2}|[lL]{1,2}[uU]?)\b", r"\1", e)
    if consts:
        e = re.sub(r"\b[A-Za-z_][A-Za-z0-9_:]*\b", lambda m: str(consts[m.group(0)]) if m.group(0) in consts else m.group(0), e)
    e = e.replace("PAGE_SIZE", str(PAGE)).replace("page_size", str(PAGE))
    if not re.fullmatch(r"[0-9a-fA-FxX\s()<>*+\-|&~]+", e) or not re.search(r"\d", e):
        return None
    try:
        v = eval(e, {"__builtins__": {}}, {})  # noqa: S307 - digits and operators only (checked above)
    except Exception:
        return None
    return v if isinstance(v, int) else None


def local_consts(code):
    """constexpr / enum / #define integer constants of one file, by plain name."""
    found = {}
    # Constants by the tree's naming only (kName, ALL_CAPS): a local variable called `bytes` is not one.
    for m in re.finditer(r"\b(k[A-Z][A-Za-z0-9_]*|[A-Z][A-Z0-9_]{2,})\s*=\s*([^;,{}\n]+)[;,]", code):
        v = number(m.group(2), found)
        if v is not None and m.group(1) not in found:
            found[m.group(1)] = v
    for m in re.finditer(r"^\s*#\s*define\s+([A-Za-z_][A-Za-z0-9_]*)\s+(.+)$", code, re.M):
        v = number(m.group(2), found)
        if v is not None and m.group(1) not in found:
            found[m.group(1)] = v
    return found


def mask_alignment(mask):
    """The alignment a physical mask asks for: one past its low zero bits (IOBufferMemoryDescriptor::initWithPhysicalMask)."""
    if mask is None or mask <= 0:
        return None
    return (mask & -mask)


def scan_text(name, text):
    code = strip_comments(text)
    consts = local_consts(code)
    lines = text.split("\n")
    sites = []
    for m in CALL.finditer(code):
        args, _ = call_args(code, m.end())
        line = code.count("\n", 0, m.start()) + 1
        if not args or len(args) < 3:
            continue
        factory = m.group(1)
        options, capacity, last = args[1], args[2], args[3] if len(args) > 3 else ""
        flag = "kIOMemoryPhysicallyContiguous" in options
        pageable = "kIOMemoryPageable" in options
        align = None
        if factory == "inTaskWithOptions":
            align = number(last, consts) if last else 1
            align_text = last or "1"
        else:
            align = mask_alignment(number(last, consts))
            align_text = "mask " + last
        above = align is not None and align > PAGE
        unknown = align is None
        reason = any("PIANOMEM-CONTIG:" in l for l in lines[max(0, line - 3):line])
        size = number(capacity, consts)
        sites.append({
            "file": name, "line": line, "factory": factory, "capacity": " ".join(capacity.split()), "bytes": size,
            "alignment": " ".join(align_text.split()), "alignment_value": align, "flag": flag, "pageable": pageable,
            "contiguous": flag or above, "accidental": above and not flag and factory == "inTaskWithOptions",
            "unknown_alignment": unknown and not flag, "reason": reason,
            "snippet": " ".join(lines[line - 1].split())[:120],
        })
    return sites


def scan(root):
    sites = []
    base = Path(root) / "package"
    for path in sorted(base.rglob("*")):
        rel = path.relative_to(root).as_posix()
        if path.suffix not in SUFFIXES or any(p in "/" + rel for p in SKIP_PARTS) or any(s in path.name for s in SKIP_NAMES):
            continue
        text = path.read_text(errors="replace")   # a source that cannot be read ends the lint: skipped, it would pass
        if "IOBufferMemoryDescriptor::inTask" in text:
            sites += scan_text(rel, text)
    return sites


def judge(sites, baseline):
    waived = baseline.get("accidental_waivers", [])
    counts = baseline.get("contiguous_counts", {})
    failures, notes = [], []
    for s in sites:
        if s["accidental"]:
            w = next((w for w in waived if w["file"] == s["file"] and w["contains"] in s["capacity"] + " " + s["snippet"]), None)
            if w:
                notes.append(f"R1 waived ({w['gap']}): {s['file']}:{s['line']} alignment {s['alignment']} of {s['capacity']}")
            else:
                failures.append(f"R1 {s['file']}:{s['line']}: alignment {s['alignment']} is above the page size without "
                                f"kIOMemoryPhysicallyContiguous: XNU makes all of '{s['capacity']}' physically contiguous")
        if s["unknown_alignment"]:
            notes.append(f"R1 unresolved alignment: {s['file']}:{s['line']} '{s['alignment']}' (read it by hand)")
    by_file = {}
    for s in sites:
        if s["contiguous"] and not s["reason"]:
            by_file.setdefault(s["file"], []).append(s)
    for f, group in sorted(by_file.items()):
        pinned = counts.get(f, 0)
        if len(group) > pinned:
            where = ", ".join(str(s["line"]) for s in group)
            failures.append(f"R2 {f}: {len(group)} contiguous allocations without a PIANOMEM-CONTIG reason (lines {where}), "
                            f"the baseline allows {pinned}: give the new one its hardware reason or make it scattered")
        elif len(group) < pinned:
            notes.append(f"R2 {f}: {len(group)} unexplained contiguous allocations, the baseline says {pinned}: lower the baseline")
    return failures, notes


def make_baseline(sites, old):
    counts = {}
    for s in sites:
        if s["contiguous"] and not s["reason"]:
            counts[s["file"]] = counts.get(s["file"], 0) + 1
    waivers = old.get("accidental_waivers", [])
    return {"comment": "check-driver-memory.py baseline: contiguous sites without a PIANOMEM-CONTIG reason, per file; "
                       "accidental-contiguity waivers name the gap that removes them (POLICY-system-memory.md section 4)",
            "contiguous_counts": dict(sorted(counts.items())), "accidental_waivers": waivers}


def self_test():
    src = '''
    // IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, 0, 1, 65536) in a comment is ignored
    constexpr uint32_t kBlock = 2U << 20;
    void a() { auto *x = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
        IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryMapperNone), backing.bytes, 16384); }
    void b() { auto *x = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut, bytes, 4096); }
    void c() { auto *x = IOBufferMemoryDescriptor::inTaskWithOptions(nullptr, options | kIOMemoryPageable, size, PAGE_SIZE); }
    // PIANOMEM-CONTIG: the SMMU walker reads the table by physical address
    void d() { auto *x = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous), tables, 0x0000000fffffc000ull); }
    void e() { auto *x = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, kIODirectionInOut, bytes, 0x0000000fffe00000ull); }
    void f() { auto *x = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIOMemoryPhysicallyContiguous, (64 + 1) * kBlock, kBlock); }
    void g() { auto *x = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, kIODirectionInOut, n, 0x0000000ffffff000ull); }
    '''
    sites = scan_text("x.cpp", src)
    checks = [
        (len(sites) == 7, "seven sites, the commented one ignored"),
        (sites[0]["accidental"] and sites[0]["contiguous"], "16384 without the flag is accidental contiguity"),
        (not sites[1]["contiguous"] and not sites[2]["contiguous"], "page-size alignment is scattered"),
        (sites[2]["pageable"], "the pageable option is seen"),
        (sites[3]["contiguous"] and sites[3]["reason"], "a reasoned contiguous table"),
        (sites[4]["contiguous"] and not sites[4]["flag"] and sites[4]["alignment_value"] == 0x200000, "a 2 MiB mask is contiguous"),
        (sites[5]["contiguous"] and not sites[5]["accidental"] and sites[5]["bytes"] == 65 * (2 << 20), "the flag with a constant size"),
        (not sites[6]["contiguous"], "a page-aligned mask is scattered"),
    ]
    fails, _ = judge(sites, {})
    checks.append((sum(f.startswith("R1") for f in fails) == 1 and sum(f.startswith("R2") for f in fails) == 1, "no baseline: one R1, one R2 for the file"))
    base = make_baseline(sites, {"accidental_waivers": [{"file": "x.cpp", "contains": "backing.bytes", "gap": "G1"}]})
    fails, notes = judge(sites, base)
    checks.append((not fails and any("waived (G1)" in n for n in notes), "the baseline with a waiver passes"))
    more = scan_text("x.cpp", src + "void h(){IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIOMemoryPhysicallyContiguous, n, 4096);}")
    fails, _ = judge(more, base)
    checks.append((len(fails) == 1 and fails[0].startswith("R2"), "a new unexplained contiguous site fails"))
    checks.append((number("(kExtraBlocks + 1) * kBlock", {"kExtraBlocks": 64, "kBlock": 2 << 20}) == 65 * (2 << 20), "constant folding"))
    checks.append((number("bytes") is None and number("__import__('os')") is None, "a non-numeric expression is not evaluated"))
    bad = [what for ok, what in checks if not ok]
    for what in bad:
        print("self-test FAIL:", what)
    print(f"check-driver-memory self-test: {len(checks) - len(bad)} of {len(checks)} passed")
    return 1 if bad else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    here = Path(__file__).resolve()
    ap.add_argument("--root", default=str(here.parents[2]))
    ap.add_argument("--baseline", default=str(here.with_name("driver-memory-baseline.json")))
    ap.add_argument("--list", action="store_true", help="print every allocation site (the inventory)")
    ap.add_argument("--write-baseline", action="store_true")
    ap.add_argument("--self-test", action="store_true")
    a = ap.parse_args()
    if a.self_test:
        return self_test()
    sites = scan(a.root)
    bpath = Path(a.baseline)
    baseline = json.loads(bpath.read_text()) if bpath.exists() else {}
    if a.write_baseline:
        bpath.write_text(json.dumps(make_baseline(sites, baseline), indent=2) + "\n")
        print(f"baseline written: {bpath}")
        return 0
    if a.list:
        for s in sites:
            kind = "ACCIDENTAL-CONTIG" if s["accidental"] else "contiguous" if s["contiguous"] else "pageable" if s["pageable"] else "scattered"
            size = f"{s['bytes'] / 1048576:.2f} MiB" if s["bytes"] else s["capacity"]
            print(f"{s['file']}:{s['line']}\t{kind}\talign={s['alignment']}\t{size}\t{'reason' if s['reason'] else '-'}")
    failures, notes = judge(sites, baseline)
    for n in notes:
        print("note:", n)
    for f in failures:
        print("FAIL:", f)
    contiguous = sum(s["contiguous"] for s in sites)
    print(f"check-driver-memory: {len(sites)} allocation sites, {contiguous} contiguous, "
          f"{sum(s['accidental'] for s in sites)} contiguous by accident, {len(failures)} failed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
