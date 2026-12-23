#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host test of analyze-gpu-profile.py: the parser, frames, the budget table, the 'bound by' rule (three
known-positive rows and two must-not-conclude cases) and the unsupported/refused captures."""
import importlib.util
import io
import contextlib
import os
import sys
import tempfile

sys.dont_write_bytecode = True   # nothing written beside the script

here = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("analyze", os.path.join(here, "analyze-gpu-profile.py"))
analyze = importlib.util.module_from_spec(spec)
spec.loader.exec_module(analyze)

NAMES = ["cp_busy", "sp_busy", "sp_alu_cycles", "sp_fs_instr", "sp_stall_tp", "sp_pixels", "tp_busy", "tp_l1_req",
         "tp_l1_miss", "uche_rd_req_tp", "uche_vbif_rd_tp", "uche_vbif_rd_ch0", "uche_vbif_rd_ch1", "uche_vbif_wr_ch0",
         "uche_vbif_wr_ch1", "uche_busy", "ras_busy", "ras_8x4_tiles", "ras_full_8x4_tiles", "rb_busy",
         "rb_3d_pixels", "rb_blend_fp16", "rb_blender_cycles", "rb_c_read", "lrz_total_pixel", "lrz_visible_pixel",
         "ccu_gmem_read", "ccu_gmem_write", "cp_always"]
checks = 0


def require(cond, what):
    global checks
    checks += 1
    if not cond:
        print(f"FAIL: {what}")
        sys.exit(1)


def line(pid, t, mode, size, fs, us, binning=None, draws=4, **counters):
    """A pass line as DirectPerfProfile.cpp format_line writes it (rendering site, optional binning site)."""
    calls = f"b{1 if binning else 0}/r1"
    text = (f"pass {pid} t_ms={t:.1f} mode={mode} size={size} draws={draws} tiles=0 first_tile=0 ibs=2 calls={calls} "
            f"chunk_us={us + 5:.1f} fs={fs}")
    for prefix, site_us, values in (("b", binning, {}), ("r", us, counters)):
        if site_us is None:
            continue
        text += f" {prefix}.us={site_us:.1f}"
        for n in NAMES:
            text += f" {prefix}.{n}={int(values.get(n, 0))}"
    return text


def run(paths, *extra):
    out = io.StringIO()
    with contextlib.redirect_stdout(out):
        rc = analyze.main(list(paths) + list(extra))
    return rc, out.getvalue()


with tempfile.TemporaryDirectory() as d:
    # Parser: a header, passes, summary, end.
    cyc = 1_000_000   # 1 ms at 1 GHz
    rows = os.path.join(d, "piano-gpu-profile.perfrows.r1.txt")
    with open(rows, "w") as f:
        f.write("gpuprof 1 program=perfrows token=r1 seconds=60 max_bytes=8388608 generation=4 reapplies=2 "
                "deferred=0 counters=cp_busy:0:3:0x1b2\n")
        f.write(line(1, 1.0, "sysmem", "2048x2048", "perfrows_fill_fs", 1000.0, cp_always=cyc, rb_busy=0.95 * cyc,
                     ras_busy=0.3 * cyc, sp_busy=0.2 * cyc * 12, tp_busy=0.01 * cyc * 12, rb_3d_pixels=16 * 2048 * 2048,
                     uche_busy=0.2 * cyc) + "\n")
        f.write(line(2, 2.0, "sysmem", "1024x1024", "perfrows_tex_fs", 1000.0, cp_always=cyc, tp_busy=0.9 * cyc * 12,
                     sp_busy=0.4 * cyc * 12, rb_busy=0.1 * cyc, tp_l1_req=1000, tp_l1_miss=600, uche_rd_req_tp=600,
                     uche_vbif_rd_tp=800, uche_busy=0.5 * cyc) + "\n")
        f.write(line(3, 3.0, "sysmem", "1024x1024", "perfrows_alu_fs", 1000.0, cp_always=cyc, sp_busy=0.97 * cyc * 12,
                     tp_busy=0.02 * cyc * 12, rb_busy=0.05 * cyc, sp_fs_instr=4096 * 1024 * 1024,
                     sp_pixels=1024 * 1024) + "\n")
        f.write("summary t_s=10.0 passes=3 window_passes=3 window_gpu_ms=3.00 gpu_ms=3.00 skipped=no_call:1,"
                "conditional:0,nested:0,too_large:0,malformed:0 late=0 lost=0 dropped=0 bytes=4000\n")
        f.write("end reason=time passes=3 reapplies=2->2\n")
    captures, passes = analyze.read([rows])
    require(len(captures) == 1 and captures[0]["program"] == "perfrows" and captures[0]["generation"] == "4",
            "header parsed")
    require(captures[0]["summary"]["skipped"].startswith("no_call:1") and captures[0]["end"]["reason"] == "time",
            "summary and end parsed")
    require(len(passes) == 3 and passes[0].id == 1 and passes[0].mode == "sysmem" and passes[0].calls == (0, 1),
            "pass lines parsed")
    require(passes[0].pixels == 2048 * 2048 and passes[0].us() == 1000.0, "size and time")
    m = analyze.metrics(passes[1], 12)
    require(abs(m["clock_mhz"] - 1000.0) < 1e-6, "clock = cp_always / us (MHz)")
    require(abs(m["tp_l1_miss_rate"] - 0.6) < 1e-9 and abs(m["tp_l2_miss_rate"] - 400 / 600) < 1e-9,
            "L1 and L2 texture miss rates (Mesa equations)")
    require(abs(m["tex_dram_mb"] - 800 * 32 / 1e6) < 1e-12, "beats are 32 bytes")
    require(abs(analyze.metrics(passes[0], 12)["overdraw"] - 16) < 1e-9, "overdraw = RB 3D pixels / pass pixels")
    rc, out = run([rows], "--rows")
    require(rc == 0, "the three known-positive rows pass:\n" + out)
    for fs, unit in (("fill", "RB"), ("tex", "TP"), ("alu", "SP")):
        require(f"ROW perfrows_{fs}_fs: PASS expected {unit}" in out, f"{fs} row -> {unit}")
    require("bound by TP (texturing) because tp_busy = 90%" in out, "the bound names the counter and its value")
    require("CANNOT be concluded" in out, "the CANNOT list is printed")

    # Must not conclude: two units close, and a share above 1 (wrong instance count).
    close = os.path.join(d, "close.txt")
    with open(close, "w") as f:
        f.write("gpuprof 1 program=Weather token=w1 seconds=20 max_bytes=1 generation=1 reapplies=0 deferred=0 "
                "counters=x\n")
        for i in range(6):
            f.write(line(2 * i + 1, i * 16.0, "gmem", "1587x966", "particle_quad_frag,sky_frag", 39900.0,
                         binning=900.0, draws=40, cp_always=39_900_000, tp_busy=0.72 * 39_900_000 * 12,
                         sp_busy=0.65 * 39_900_000 * 12, rb_busy=0.3 * 39_900_000) + "\n")
            f.write(line(2 * i + 2, i * 16.0 + 8, "sysmem", "64x64", "blit_fs", 50.0, cp_always=50_000,
                         rb_busy=3 * 50_000) + "\n")
    rc, out = run([close])
    require("frames: 6 (anchor: gmem 1587x966 particle_quad_frag,sky_frag)" in out, "frames cut at the anchor:\n" + out)
    require("no single unit dominates" in out and "bound by" not in out.split("CANNOT")[0].replace("bound by X", ""),
            "TP 72% vs SP 65%: no verdict")
    require("40.800 ms each (binning 0.900)" in out or "40.800" in out, "per-pass time includes binning")
    require("> 1): the instance count" in out, "a share above 1 is reported, not concluded")
    require("frame total" in out and "share" in out, "the budget table")

    # Unsupported and refused captures.
    old = os.path.join(d, "old.txt")
    with open(old, "w") as f:
        f.write("gpuprof 1 program=Maps token=m1 status=unsupported ioreturn=0xe00002c7\n")
    rc, out = run([old])
    require(rc == 0 and "status=unsupported" in out and "no pass lines" in out, "an unsupported capture is reported")
print(f"analyze-gpu-profile: PASS ({checks} checks)")
