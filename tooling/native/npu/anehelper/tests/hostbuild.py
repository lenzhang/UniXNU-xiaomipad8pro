# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the host test programs. Every source is compiled once per content and flags: the objects are kept in the folder
ANEHELPER_TEST_BUILD names (run-anehelper-host.sh makes one for all suites), else in the caller's own folder."""
import hashlib
import os
import subprocess
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

HERE = Path(__file__).resolve().parent
SRC = HERE.parent
# ANEHELPER_PLAIN=1: the same builds without the sanitizers (what the sanitizers' own checks can hide is seen then).
CHECKED = ("-O1", "-g") if os.environ.get("ANEHELPER_PLAIN") else ("-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined")
FAST = ("-O2",)
WARN = ("-Wall", "-Wextra", "-Werror", "-DACCELERATE_NEW_LAPACK")
GRAPH = ("anegraph.c", "anemil.c", "anehwx.c", "anecache.c")
EXECUTOR = ("anegraph_cpu.c",) + GRAPH            # the plain executor the translations are compared with
CORE = ("anecore.c", "anestore.c", "aneworker.c", "anecpu.c", "anecut.c", "aneport.c", "anereader.c", "anegraph_flat.c") + GRAPH
HELPER = ("anehelper_main.c", "anegate.c") + CORE
CPU_CHILD = ("anecpu_child.c",)
# The skeleton itself, on the model of the DSP's units and shell (../dsp-skel/tests/model), in the place of the FastRPC port.
MODEL = ("../dsp-skel/npu_skel.c", "../dsp-skel/tests/model/skel_host.c")
NPU = ("anenpu.c", "aneprobe.c", "anegraph_cpu.c") + MODEL
DSP_CHILD = ("anedsp_child.c", "anegraph_flat.c", "anecache.c") + NPU
SKEL, RPC = SRC.parent / "dsp-skel", SRC.parents[1] / "fastrpc/include"
OWN = {"npu_skel.c": ("-DNPU_SKEL_HOST_MODEL", "-I", str(SKEL / "tests/model")), "skel_host.c": ("-I", str(RPC)), "anenpu.c": ("-I", str(RPC), "-I", str(SKEL))}
INJECT = ("-DPIANO_ANE_CPU_INJECT", "-DPIANO_ANE_DSP_INJECT")     # failures on demand
# The identity switch as root, without root (tests/ugid_seam.c): only for these sources, the others keep the real calls.
SEAM = ("-Dpthread_setugid_np=seam_setugid", "-Dgeteuid=seam_geteuid", "-Dgetegid=seam_getegid", "-Dproc_pidinfo=seam_proc_pidinfo")
SEAMED = ("anestore.c", "anecore.c", "tests/ugid_seam.c")
# ANEHELPER_TEST_SLOW (hostpace.py): the test builds of these children are late with everything they do (tests/slow_child.c).
SLOW = ("-Drecvmsg=slow_recvmsg", "-Ddispatch_async=slow_dispatch_async") if os.environ.get("ANEHELPER_TEST_SLOW") else ()
SLOWED = ("anecpu_child.c", "anedsp_child.c", "tests/anechild_liar.c")
FRAMEWORKS = ("-framework", "Accelerate", "-framework", "CoreFoundation", "-framework", "IOSurface", "-lcompression")


def build_version():
    """The cache's version stamp, the same recipe as build-anehelper.sh: a hash of every helper source and the
    skeleton's ABI header."""
    h = hashlib.sha256(b"piano-ane-build 1\n")
    for p in sorted(list(SRC.glob("*.c")) + list(SRC.glob("*.h")), key=lambda p: p.name):
        h.update(p.name.encode() + b"\0")
        h.update(p.read_bytes())
    h.update((SKEL / "npu_skel_abi.h").read_bytes())
    return h.hexdigest()


BUILD_VERSION = build_version()
VERSION_FLAG = '-DPIANO_ANE_BUILD_VERSION="%s"' % BUILD_VERSION


def compile_one(source, mode, include, folder):
    include += OWN.get(source.name, ())
    warn = () if source.name == "npu_skel.c" else WARN
    headers = [f for d in (SRC, HERE) for f in sorted(d.glob("*.h"))]
    if source.name in OWN:
        headers += [f for d in (SKEL, SKEL / "tests/model", RPC) for f in sorted(d.glob("*.h"))]
    h = hashlib.sha256(repr((mode, warn, include, VERSION_FLAG)).encode())
    for f in [source] + headers:
        h.update(f.read_bytes())
    out = folder / ("%s-%s.o" % (source.stem, h.hexdigest()[:20]))
    if not out.is_file():
        part = out.with_suffix(".%d.new" % os.getpid())
        subprocess.run(["xcrun", "clang", "-c", *mode, *warn, VERSION_FLAG, *include, "-o", str(part), str(source)], check=True)
        os.replace(part, out)
    return str(out)


def build(exe, sources, mode=CHECKED, include=(), link=(), seam=False):
    """sources: names relative to the helper's folder; include: compiler arguments (folders, definitions); seam: the
    sources of SEAMED get SEAM (add tests/ugid_seam.c to sources)."""
    folder = Path(os.environ.get("ANEHELPER_TEST_BUILD") or Path(exe).parent)
    flags = lambda s: tuple(include) + (SEAM if seam and s in SEAMED else ()) + (SLOW if s in SLOWED else ())
    if SLOW and set(sources) & set(SLOWED):
        sources = tuple(sources) + ("tests/slow_child.c",)
    with ThreadPoolExecutor(4) as pool:
        objects = list(pool.map(lambda s: compile_one(SRC / s, mode, flags(s), folder), sources))
    subprocess.run(["xcrun", "clang", *mode, "-o", str(exe), *objects, *link, *FRAMEWORKS], check=True)

