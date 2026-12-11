"""Verify the boot arguments and bound Data store of an installed ESP, log the memory plan its boot probed, and (from the
command line) list the held list of a boot's /chosen with its names and the sums it must close."""

import argparse
import plistlib
import re
import shlex
import struct
import subprocess
import sys
from pathlib import Path
from xml.parsers.expat import ExpatError


BOOT_PROBE = (
    "/usr/sbin/sysctl -n kern.bootsessionuuid && "
    "/usr/sbin/sysctl -n kern.bootargs && "
    "/usr/sbin/ioreg -a -l -p IODeviceTree -r -n chosen -d 1 && "
    "/usr/sbin/sysctl -n kern.bootsessionuuid"
)
BOOT_UUID = re.compile(r"[0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12}", re.I)
STORE = re.compile(
    r"^NativeRamBlock: Data store state (\d+) [^\r\n]*?first LBA (\d+),"
    r"[^\r\n]*?\bseed ([0-9a-f]{8}), store seed ([0-9a-f]{8})(?:,|\s|$)",
    re.M,
)
# Console lines of the drivers a needed argument is proven by. A token whose reader is gone is not here: the GPU cap, the
# extra-RAM pools and the GPU tier (IMPL-WP3, IMPL-WP5) and piano-gpu-user-vm, whose "gpu bo backing: user fallback" line
# the kext no longer prints (IMPL-WP5), are read by nothing.
DRIVER_ARGS = {
    "piano-usb": r"^PianoDwc3: start: piano-usb=(\d+) ",
    "piano-usb-net": r"^PianoDwc3: start: [^\n]*?\bnet=(\d+) ",
    "piano-backlight": r"^PianoBacklight: start: piano-backlight=(\d+) ",
    "piano-backlight-keys": r"^PianoBacklight: start: [^\n]*?, keys (\d+),",
    "piano-backlight-auto": r"^PianoBacklight: start: [^\n]*?\(piano-backlight-auto=(1):",
    "piano-audio": r"^PianoAudio: start: piano-audio=(\d+) ",
    "piano-audio-gain": r"^PianoAudio: live: level \d+: [^\n]*?playing gain (\d+) ",
    "piano-video": r"^PianoVideo: start: piano-video=(\d+) ",
    "piano-video-vt": r"^PianoVideo: vt attach: piano-video-vt=(\d+) ",
}
# Retired tokens a needed-arguments line may still name: nothing proves them and nothing is held against them.
RETIRED_ARGS = ("piano-gpu-mem-cap-mib", "piano-gpu-user-vm", "piano-gpu-tier", "piano-video-4k", "vm_compression_limit")
MIB = 1 << 20
# Installed Step 3.6.12 floors: measured pre-carve-out memory less DarwinBoot 0009's low DMA arena.
FASTRPC_DMA_BYTES = 25 * MIB
MEM_MIN = {"16g": 16_224_788_480 - FASTRPC_DMA_BYTES, "24g": 24_743_415_808 - FASTRPC_DMA_BYTES}
PLAN_LEVELS = {0: "L0", 1: "L1", 2: "L2"}


class MissingBootEvidence(ValueError):
    """The capture or transport cannot establish the live identity."""


def effective(line, keys):
    settings = {}
    for word in shlex.split(line):
        key = word.partition("=")[0]
        if key in keys and settings.setdefault(key, word) != word:
            raise ValueError(f"conflicting installed boot arguments for {key}")
    return settings


def need_args(line, needed):
    required = effective(needed, {word.partition("=")[0] for word in needed.split()})
    settings = effective(line, required)
    if settings != required:
        raise ValueError("NEED_ARGS do not match the effective boot arguments")


def argument_profile(cmdline, split):
    if not isinstance(cmdline, str) or not isinstance(split, dict) or not isinstance(split.get("tail", ""), str):
        raise ValueError("invalid installed boot-argument record")
    selector = effective(cmdline, {"piano-boot-args"}).get("piano-boot-args")
    if selector is None:
        tail_property = "piano-boot-args"
    elif selector == "piano-boot-args=0":
        tail_property = None
    elif re.fullmatch(r"piano-boot-args=[A-Za-z0-9._-]{1,15}", selector):
        tail_property = selector.replace("=", "-")
    else:
        raise ValueError("invalid installed ADT boot-args selector")

    tail = split.get("tail", "").strip(" ")
    if split and (tail_property is None or split.get("property") != tail_property or not tail):
        raise ValueError("installed ADT boot-args tail is missing or belongs to a different entry")
    if selector not in (None, "piano-boot-args=0") and not tail:
        raise ValueError("installed ADT boot-args tail is missing or belongs to a different entry")
    args = " ".join(part for part in (cmdline, tail) if part)
    if not re.fullmatch(r"[ -~]{1,4095}", args):
        raise ValueError("invalid installed boot-argument text")
    return {"cmdline": cmdline, "tail": tail, "tail_property": tail_property, "args": args}


def legacy_clip(line):
    # k27 0066's BOOT_LINE_LENGTH buffer keeps only whole arguments.
    prefix = line[:1023]
    if len(line) > 1023 and line[1023] != " " and not prefix.endswith(" "):
        prefix = prefix.rpartition(" ")[0]
    return prefix.rstrip(" ")


def chosen_observation(reported, tail_property):
    try:
        before, cmdline, frame = reported.split("\n", 2)
        xml, after = frame.rstrip("\r\n").rsplit("\n", 1)
        if not BOOT_UUID.fullmatch(before) or before != after:
            raise ValueError
        roots = plistlib.loads(xml.encode())
        chosen, = [node for node in roots if node.get("IORegistryEntryName") == "chosen"]
    except (AttributeError, ValueError, TypeError, plistlib.InvalidFileException, ExpatError) as exc:
        raise MissingBootEvidence("missing or malformed same-boot /chosen read") from exc
    raw = chosen.get(tail_property, b"") if tail_property else b""
    if not isinstance(raw, bytes):
        raise MissingBootEvidence("malformed /chosen boot-args property")
    text, nul, padding = raw.partition(b"\0")
    if raw and (not nul or any(padding) or any(not 0x20 <= byte <= 0x7e for byte in text)):
        raise MissingBootEvidence("malformed /chosen boot-args property")
    tail = text.decode("ascii").strip(" ")
    return cmdline, tail


def check_legacy(profile, reported):
    if not re.fullmatch(r"[ -~]{1,1023}", reported):
        raise MissingBootEvidence("missing or malformed kern.bootargs")
    if reported not in {profile["cmdline"], legacy_clip(profile["cmdline"]), legacy_clip(profile["args"])}:
        raise ValueError("kern.bootargs differs from the ESP cmdline and its k27 clip")


def check_driver_args(data, needed, must_show):
    for word in needed.split():
        key, _, expected = word.partition("=")
        if key in RETIRED_ARGS:
            continue   # no reader prints a line for a retired token: the argument line alone is checked (need_args)
        pattern = DRIVER_ARGS.get(key)
        seen = set(re.findall(pattern, data, re.M)) if pattern else set()
        if not seen and key in must_show:
            raise MissingBootEvidence(f"no same-boot console evidence for {key}")
        if seen and seen != {expected}:
            raise ValueError(f"same-boot driver value differs for {key}")


def _u64(raw):
    return struct.unpack("<Q", raw)[0] if isinstance(raw, (bytes, bytearray)) and len(raw) == 8 else None


# /chosen/darwinboot-memory-held: the held list DarwinBoot 0006 publishes after ExitBootServices (k27 0143 prints it): the DRAM
# below 4 GiB the VM does not manage, the low bank less the adopted outside runs, as 32 records of 17 bytes (a u64 base, a u64
# size, and the byte the final EFI map answered over that run). The constants are MemoryPlan.h's (tooling/adt/memory_plan.py
# compiles that header and checks them: HeldListFixtures). The type byte: a memory type, | 0x80 when every descriptor over the
# run is EFI_RUNTIME, 0xfe where the map says more than one thing or describes the run only partly, 0xff where it has none.
HELD_RECORD, HELD_SLOTS = 17, 32
HELD_BYTES = HELD_RECORD * HELD_SLOTS
HELD_NONE, HELD_MIXED, HELD_RUNTIME = 0xff, 0xfe, 0x80
LOW_REGION_END = 1 << 32


def held_runs(chosen):
    """The held list of a /chosen (a dict of the node's properties): (state, [(base, size, type)]). `written` with the runs in
    the property's order; `overflow` (the list did not fit: the one record says how many runs are held, none is listed);
    `absent` (no such property: an ESP without the placeholder); `malformed` (not 544 bytes); `not written` (the zeroed
    placeholder: an L1 boot, or a DarwinBoot before the list)."""
    raw = chosen.get("darwinboot-memory-held") if chosen else None
    if not isinstance(raw, (bytes, bytearray)):
        return "absent", []
    raw = bytes(raw)
    if len(raw) != HELD_BYTES:
        return "malformed", []
    rows = []
    for index in range(HELD_SLOTS):
        base, size, kind = struct.unpack_from("<QQB", raw, HELD_RECORD * index)
        if not base:
            if index == 0 and size:
                return "overflow", []
            break                                   # the zeroed records after the list
        if size and (base + size) % (1 << 64) >= base:
            rows.append((base, size, kind))
    return ("written", rows) if rows else ("not written", [])


def _pairs(raw, slots):
    """The (base, size) rows of a 16-byte-record placeholder property (a zeroed row ends it)."""
    if not isinstance(raw, (bytes, bytearray)) or len(raw) != 16 * slots:
        return []
    return [struct.unpack_from("<QQ", raw, 16 * index) for index in range(slots) if any(raw[16 * index:16 * index + 16])]


def _held_text(state, runs):
    if state != "written":
        return state if state != "overflow" else "overflow (not listed)"
    total = sum(size for _, size, _ in runs)
    return f"{len(runs)} run(s), 0x{total:x} bytes ({total / MIB:.1f} MiB)"


def _size_text(size):
    return f"{size >> 10} KiB" if size < MIB else f"{size / MIB:.3f}".rstrip("0").rstrip(".") + " MiB"


def _type_text(kind):
    if kind == HELD_NONE:
        return "none"
    if kind == HELD_MIXED:
        return "mixed"
    return f"{kind & 0x7f}" + (" runtime" if kind & HELD_RUNTIME else "")


_RAM_NAMES = None


def piano_ram_names():
    """PianoRam.h's own answers for a held run (package/include/PianoRam.h, compiled once with the host's C++ compiler):
    (name(base, bytes), parts(base, bytes)) where the name is a firmware row's, `firmware rows`, `partly unnamed` or
    `unnamed` - never a guess - and the parts are (bytes in rows, bytes no row names, rows touched). None when the header
    does not compile here: a report then says that it cannot name, it does not invent names."""
    global _RAM_NAMES
    if _RAM_NAMES is not None:
        return _RAM_NAMES or None
    import ctypes
    import subprocess
    import tempfile
    device = Path(__file__).resolve().parents[2]
    try:
        with tempfile.TemporaryDirectory(prefix="piano-ram-names-") as tmp:
            root = Path(tmp)
            (root / "names.cpp").write_text(r'''
#include "PianoRam.h"
extern "C" const char *pr_held_name(unsigned long long base, unsigned long long bytes) { return pianoram::heldName(base, bytes); }
extern "C" void pr_held_parts(unsigned long long base, unsigned long long bytes, unsigned long long *in_rows,
                              unsigned long long *unnamed, unsigned int *rows) {
  const pianoram::HeldParts p = pianoram::heldParts(base, bytes);
  *in_rows = p.inRows; *unnamed = p.unnamed; *rows = p.rows;
}
''')
            library = root / "names.dylib"
            subprocess.run(["clang++", "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror", "-shared", "-fPIC", "-I",
                            str(device / "package/include"), str(root / "names.cpp"), "-o", str(library)], check=True,
                           capture_output=True)
            lib = ctypes.CDLL(str(library))
    except (OSError, subprocess.CalledProcessError):
        _RAM_NAMES = False
        return None
    lib.pr_held_name.argtypes = [ctypes.c_uint64, ctypes.c_uint64]
    lib.pr_held_name.restype = ctypes.c_char_p
    lib.pr_held_parts.argtypes = [ctypes.c_uint64, ctypes.c_uint64] + [ctypes.POINTER(ctypes.c_uint64)] * 2 + [ctypes.POINTER(ctypes.c_uint)]

    def name(base, size):
        return lib.pr_held_name(base, size).decode("ascii")

    def parts(base, size):
        in_rows, unnamed, rows = ctypes.c_uint64(), ctypes.c_uint64(), ctypes.c_uint()
        lib.pr_held_parts(base, size, ctypes.byref(in_rows), ctypes.byref(unnamed), ctypes.byref(rows))
        return in_rows.value, unnamed.value, rows.value

    _RAM_NAMES = (name, parts)
    return _RAM_NAMES


def held_report(chosen, memsize=None, names=True):
    """The held list of a boot's /chosen, run by run (its bytes, the EFI type the final map showed, and its name: a row of
    PianoRam.h's table, or `unnamed`), and the two sums it must close:
      the low bank = held + adopted   (the first DDR bank up to 4 GiB, against darwinboot-memory-outside)
      label - hw.memsize = held + excluded + headroom
    (label: dram-size, the sum of the DDR banks; excluded: darwinboot-memory-excluded; headroom: MAIN's end less the
    window). `memsize` is hw.memsize of the same boot, or None to leave the second sum unchecked. A list of lines; the last
    is RESULT PASS or RESULT FAIL."""
    state, runs = held_runs(chosen)
    lines = [f"held list: {_held_text(state, runs)}"]
    checks = []
    if state != "written":                      # absent, not written, malformed, overflow: no list to check
        return lines + ["RESULT FAIL"]
    namer = piano_ram_names() if names else None
    named = unnamed = pieces = no_row = 0
    for base, size, kind in runs:
        where = ""
        if namer:
            label, (in_rows, not_named, rows) = namer[0](base, size), namer[1](base, size)
            named += in_rows
            unnamed += not_named
            pieces += rows
            no_row += in_rows == 0
            where = f"  {label}" + (f" ({rows} row(s), {_size_text(not_named)} no row names)" if label == "partly unnamed" else "")
        lines.append(f"  [0x{base:x},0x{base + size:x})  {_size_text(size):>12}  EFI type {_type_text(kind):<12}{where}")
    if namer:
        lines.append(f"named by the table {_size_text(named)} ({pieces} piece(s)); unnamed {_size_text(unnamed)} "
                     f"({no_row} run(s) with no row)")
    else:
        lines.append("names unavailable (PianoRam.h did not compile here): the runs are listed unnamed, none is guessed")
    held_bytes = sum(size for _, size, _ in runs)
    banks = _pairs(chosen.get("darwinboot-dram-banks"), 16)
    adopted = _pairs(chosen.get("darwinboot-memory-outside"), 128)
    if banks:
        low = min(banks[0][0] + banks[0][1], LOW_REGION_END) - banks[0][0]
        adopted_bytes = sum(min(base + size, LOW_REGION_END) - base for base, size in adopted if base < LOW_REGION_END)
        ok = held_bytes + adopted_bytes == low
        checks.append(ok)
        lines.append(f"low bank 0x{banks[0][0]:x} + 0x{low:x} = held 0x{held_bytes:x} + adopted 0x{adopted_bytes:x} "
                     f"({len(adopted)} run(s)): {'equal' if ok else 'DIFFER by 0x%x' % (low - held_bytes - adopted_bytes)}")
    else:
        lines.append("low bank: no darwinboot-dram-banks in /chosen, the sum is not checked")
    label_size, plan = _u64(chosen.get("dram-size")), chosen.get("piano-memory-plan")
    excluded = sum(size for _, size in _pairs(chosen.get("darwinboot-memory-excluded"), 16))
    if memsize is None or label_size is None or not (isinstance(plan, (bytes, bytearray)) and len(plan) >= 56):
        lines.append("label - hw.memsize: hw.memsize or the plan was not given, the sum is not checked")
    else:
        window_base, window, main_end = struct.unpack_from("<3Q", plan, 24)
        rest = label_size - memsize - excluded - (main_end - window_base - window)
        ok = rest == held_bytes
        checks.append(ok)
        lines.append(f"label 0x{label_size:x} - hw.memsize 0x{memsize:x} - excluded 0x{excluded:x} - headroom "
                     f"0x{main_end - window_base - window:x} = 0x{rest:x}; held 0x{held_bytes:x}: "
                     + ("equal to the byte" if ok else f"DIFFER by {rest - held_bytes} B ({(rest - held_bytes) / 4096:g} page(s))"))
    return lines + ["RESULT PASS" if all(checks) else "RESULT FAIL"]


def capture_chosen(text):
    """The /chosen of a capture: an `ioreg -a -l -p IODeviceTree -r -n chosen -d 1` plist, or a BOOT_PROBE capture (its
    third part is that plist). None when it is neither."""
    chosen = chosen_of(text)
    if chosen is None and isinstance(text, str):
        try:
            _, _, frame = text.split("\n", 2)
            chosen = chosen_of(frame.rstrip("\r\n").rsplit("\n", 1)[0])
        except (ValueError, IndexError):
            return None
    return chosen


def probed_dram(chosen):
    """The memory plan a boot carries, from the live /chosen (a dict of the node's properties), or None without dram-base
    and dram-size. With firmware/patches/darwinboot/0006 the placeholders hold the plan DarwinBoot probed on this unit
    (piano-memory-plan: version, ladder level, run counts, the window and its end). With an older FD they are zero: the
    values are then the ADT's static line, used as they are (legacy L2)."""
    base, size = _u64(chosen.get("dram-base")), _u64(chosen.get("dram-size"))
    if base is None or size is None:
        return None
    fact = {"dram_base": base, "dram_size": size, "window": _u64(chosen.get("darwinboot-memory-size"))}
    plan = chosen.get("piano-memory-plan")
    if isinstance(plan, (bytes, bytearray)) and len(plan) >= 56 and any(plan):
        version, level, banks, excluded, outside, kept, window_base, window, main_end, usable, outside_bytes = \
            struct.unpack_from("<6I5Q", plan)
        fact.update(version=version, level=level, banks=banks, excluded=excluded, outside=outside, kept=kept,
                    window_base=window_base, window=window, main_end=main_end, usable=usable, outside_bytes=outside_bytes)
    state, runs = held_runs(chosen)
    fact.update(held_state=state, held_runs=runs, held_bytes=sum(size for _, size, _ in runs))
    return fact


def dram_cross_check(fact, unit_top=None):
    """One line for a run log: the DRAM the boot's plan names (base + size and its top), the window and the ladder level,
    against the unit's own DDR top (UNIT_TOP, bytes; a unit's recorded top may be a lower bound). A log line, never a gate:
    since the on-demand pool no ESP is built for a RAM SKU, so nothing is held against the unit here."""
    if fact is None:
        return "no dram-base/dram-size in /chosen (not this kernel's device tree)"
    # A probed plan's dram-size is the DRAM's size, not an extent from dram-base (the low bank and the high ones are apart):
    # its DDR top is MAIN's end. A static line is one run: base + size is its top.
    top = fact["main_end"] if "main_end" in fact else fact["dram_base"] + fact["dram_size"]
    where = f"DRAM {fact['dram_base']:#x} + {fact['dram_size'] >> 20} MiB (DDR top {top:#x})"
    if "level" in fact:
        where += (f", {PLAN_LEVELS.get(fact['level'], 'L?')} plan {fact['version']}: window {fact['window_base']:#x}.."
                  f"{fact['window_base'] + fact['window']:#x} ({fact['window'] // MIB} MiB), {fact['banks']} bank(s), "
                  f"{fact['excluded']} excluded and {fact['outside']} outside runs ({fact['outside_bytes'] // MIB} MiB adopted)")
    else:
        where += ", static line (no probed plan in /chosen: an FD before 0006)" + (
            f", request {fact['window'] // MIB} MiB" if fact["window"] else "")
    where += f"; held: {_held_text(fact.get('held_state', 'absent'), fact.get('held_runs', []))}"
    if unit_top is None:
        return where + "; the unit's own DDR top was never read"
    if top == unit_top:
        return where + f"; unit DDR top {unit_top:#x}: matches"
    return where + (f"; unit DDR top {unit_top:#x}: the probe read {(top - unit_top) // MIB} MiB MORE (the unit's is a lower bound)"
                    if top > unit_top else
                    f"; unit DDR top {unit_top:#x}: the probe read {(unit_top - top) // MIB} MiB LESS than the unit's own: re-probe")


def chosen_of(text):
    """The /chosen node of an `ioreg -a -l -p IODeviceTree -r -n chosen -d 1` capture (a dict of its properties), or None
    when the text is not that plist."""
    try:
        chosen, = [node for node in plistlib.loads(text.encode()) if node.get("IORegistryEntryName") == "chosen"]
    except (AttributeError, ValueError, TypeError, plistlib.InvalidFileException, ExpatError):
        return None
    return chosen


def probed_dram_report(reported):
    """dram_cross_check's line for a BOOT_PROBE capture (its third part is the /chosen plist), or None when it is not one."""
    try:
        _, _, frame = reported.split("\n", 2)
        xml, _ = frame.rstrip("\r\n").rsplit("\n", 1)
    except (AttributeError, ValueError, TypeError):
        return None
    return dram_cross_check(probed_dram(chosen_of(xml)))


def live_identity(profile, needed, console, source, reported):
    need_args(profile["args"], needed)
    try:
        data = console.read_bytes().decode(errors="replace")
    except OSError as exc:
        raise MissingBootEvidence("cannot read the disk-boot console") from exc
    must_show = set()
    if source == "chosen":
        cmdline, tail = chosen_observation(reported, profile["tail_property"])
        check_legacy(profile, cmdline)
        if tail != profile["tail"]:
            raise ValueError("live /chosen boot-args tail differs from the ESP")
        proof = "kern.bootargs and exact /chosen tail"
        probed = probed_dram_report(reported)
        if probed:
            print(f"probed memory: {probed}")   # the post-boot cross-check of the memory plan (IMPL-WP8): a log line
    elif source == "console-replay":
        # The archived launchd line was interleaved. The replay supplies only its intact cmdline
        # segment and requires positive driver evidence for every requested argument beyond it.
        cmdline = reported.rstrip("\r\n")
        check_legacy(profile, cmdline)
        observed = effective(cmdline, {word.partition("=")[0] for word in needed.split()})
        must_show = {word.partition("=")[0] for word in needed.split()
                     if observed.get(word.partition("=")[0]) != word}
        proof = "archived cmdline and requested driver values (replay)"
    else:
        raise MissingBootEvidence("unsupported live boot evidence source")

    check_driver_args(data, needed, must_show)
    stores = set(STORE.findall(data))
    if not stores:
        raise MissingBootEvidence("console lacks a parseable owner Data store line")
    if stores != {("2", str(profile["lba"]), profile["seed"], profile["seed"])}:
        raise ValueError("console does not show the recorded owner Data store resumed")
    print(f"installed identity matched via {proof}; resumed owner Data verified")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="Check installed memory from a hw.memsize reading or a /chosen capture.")
    parser.add_argument("capture", nargs="?", type=Path,
                        help="ioreg -a -l -p IODeviceTree -r -n chosen -d 1, or a BOOT_PROBE capture")
    parser.add_argument("--memsize", type=lambda value: int(value, 0), help="sysctl -n hw.memsize of the same boot")
    parser.add_argument("--verify-memsize", choices=MEM_MIN, metavar="SKU",
                        help="compare --memsize to the installed floor for 16g or 24g without a capture")
    parser.add_argument("--no-names", action="store_true", help="list the runs without the table's names")
    arguments = parser.parse_args()
    if arguments.verify_memsize:
        if arguments.memsize is None:
            parser.error("--verify-memsize requires --memsize")
        floor = MEM_MIN[arguments.verify_memsize]
        ok = arguments.memsize >= floor
        print(f"hw.memsize {arguments.memsize} B; {arguments.verify_memsize} minimum {floor} B: {'PASS' if ok else 'FAIL'}")
        sys.exit(0 if ok else 1)
    if arguments.capture is None:
        parser.error("provide a /chosen capture or --verify-memsize SKU --memsize BYTES")
    chosen = capture_chosen(arguments.capture.read_text())
    if chosen is None:
        sys.exit(f"{arguments.capture}: not a /chosen plist")
    report = held_report(chosen, arguments.memsize, names=not arguments.no_names)
    print("\n".join(report))
    sys.exit(0 if report[-1] == "RESULT PASS" else 1)
