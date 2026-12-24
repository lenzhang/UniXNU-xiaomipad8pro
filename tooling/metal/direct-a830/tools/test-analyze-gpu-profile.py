#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host test of analyze-gpu-profile.py: the row signatures on a real capture (testdata: pad1 12-24, the rows2 file of
captures-rows, the one with DCVS low-clock fill passes) in full and compact form, ceiling verdicts and the absence of
busy verdicts, per-occurrence division, frames from frame lines (and the approximate anchor without them), dropped
lines, the sp-set derived metrics and the per-draw section.

Extra arguments are more row captures to check (e.g. every perfrows file of a new tablet run)."""
import contextlib
import importlib.util
import io
import os
import sys
import tempfile

sys.dont_write_bytecode = True   # nothing written beside the script

here = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("analyze", os.path.join(here, "analyze-gpu-profile.py"))
analyze = importlib.util.module_from_spec(spec)
spec.loader.exec_module(analyze)
ROWS = os.path.join(here, "testdata", "perfrows-pad1-20261224-rows2.txt")

WORK = ["cp_busy", "sp_busy", "sp_alu_cycles", "sp_fs_instr", "sp_stall_tp", "sp_pixels", "tp_busy", "tp_l1_req",
        "tp_l1_miss", "uche_rd_req_tp", "uche_vbif_rd_tp", "uche_vbif_rd_ch0", "uche_vbif_rd_ch1", "uche_vbif_wr_ch0",
        "uche_vbif_wr_ch1", "uche_busy", "ras_busy", "ras_8x4_tiles", "ras_full_8x4_tiles", "rb_busy",
        "rb_3d_pixels", "rb_blend_fp16", "rb_blender_cycles", "rb_c_read", "lrz_total_pixel", "lrz_visible_pixel",
        "ccu_gmem_read", "ccu_gmem_write", "cp_always"]
SP = ["sp_busy", "sp_stall_vpc", "sp_stall_tp", "sp_stall_uche", "sp_stall_rb", "sp_nonexec", "sp_wave_ctx_cycles",
      "sp_fs_wave_cycles", "sp_fs_wave_samples", "sp_long_sync", "sp_short_sync", "sp_fs_tex", "sp_fs_cflow",
      "sp_fs_efu", "sp_fs_full_alu", "sp_fs_half_alu", "sp_fs_bary", "sp_fs_instr", "sp_pixels_killed",
      "sp_icl1_req", "sp_icl1_miss", "sp_quads", "sp_efu_cycles", "sp_branch_diverge", "hlsq_stall_sp_fs",
      "hlsq_fs_stall", "hlsq_fs_starving_sp", "hlsq_fs_wave_ctx_cycles", "hlsq_l0_ins_miss", "hlsq_l0_ins_hit",
      "rb_3d_pixels", "cp_always"]
checks = 0


def require(cond, what):
    global checks
    checks += 1
    if not cond:
        print(f"FAIL: {what}")
        sys.exit(1)


def header(version, program, token, names, extra=""):
    counters = ",".join(f"{n}:0:0:0x0" for n in names)
    return f"gpuprof {version} program={program} token={token} {extra} seconds=30 counters={counters}\n"


def full(pid, mode, size, fs, us, values, names, draws=4, calls="b0/r1", fence=0, binning=None):
    """A pass line as format_line writes it (format=full)."""
    text = (f"pass {pid} t_ms=1.0 mode={mode} size={size} draws={draws} tiles=0 first_tile=0 ibs=2 calls={calls} "
            f"chunk_us={us + 5:.1f}" + (f" fence={fence}" if fence else "") + f" fs={fs}")
    for prefix, site_us, vals in (("b", binning and binning[0], binning and binning[1]), ("r", us, values)):
        if site_us is None:
            continue
        text += f" {prefix}.us={site_us:.1f}" + "".join(f" {prefix}.{n}={int(vals.get(n, 0))}" for n in names)
    return text + "\n"


def compact(pid, mode, size, fs, us, values, names, draws=4, calls="b0/r1", fence=0):
    """The same pass as format=compact writes it."""
    return (f"p {pid} t=1.0 m={mode} s={size} d={draws} ti=0 ft=0 ib=2 c={calls} cu={us + 5:.1f} fe={fence} f={fs} "
            f"r={us:.1f}," + ",".join(str(int(values.get(n, 0))) for n in names) + "\n")


def run(paths, *extra):
    out = io.StringIO()
    with contextlib.redirect_stdout(out):
        rc = analyze.main(list(paths) + list(extra))
    return rc, out.getvalue()


def to_compact(src, dst):
    """Rewrites a gpuprof 1 full capture as gpuprof 2 compact lines: the analyzer must read both the same."""
    names = None
    with open(src) as f, open(dst, "w") as out:
        for line in f:
            words = line.split()
            if words[0] == "gpuprof":
                names = [t.split(":")[0] for t in line.split("counters=")[1].split()[0].split(",")]
                out.write(line.replace("gpuprof 1 ", "gpuprof 2 ").replace(" seconds=", " set=work format=compact "
                                                                           "seconds="))
            elif words[0] == "pass":
                k = analyze.keys_of(words[2:])
                values = {n: float(k[f"r.{n}"]) for n in names}
                out.write(compact(int(words[1]), k["mode"], k["size"], k["fs"], float(k["r.us"]), values, names,
                                  draws=int(k["draws"]), calls=k["calls"]))
            else:
                out.write(line)


with tempfile.TemporaryDirectory() as d:
    # 1. The known-positive rows on a real capture: each row limited by its own ceiling, the others low.
    rc, out = run([ROWS], "--rows")
    require(rc == 0, "the real row capture passes its signatures:\n" + out)
    for fs, short in (("fill", "px"), ("tex", "tex"), ("alu", "instr")):
        require(f"ROW perfrows_{fs}_fs: PASS limiter {short} (" in out, f"{fs} row -> {short}")
    require("ROW perfrows_fill_fs: PASS limiter px (instr 6.9%, px 110.7%, tex 0.0%; 30 passes)" in out,
            "fill row shares (DCVS low-clock passes inside):\n" + out)
    require("bound by" not in out, "no busy verdict is printed")
    require("non-idle per instance (not a bound): SP 100%" in out, "busy is printed as non-idle")
    compact_rows = os.path.join(d, "rows-compact.txt")
    to_compact(ROWS, compact_rows)
    rc2, out2 = run([compact_rows], "--rows")
    rows_of = lambda text: [line for line in text.splitlines() if line.startswith("ROW ")]
    require(rc2 == 0 and rows_of(out2) == rows_of(out), "compact lines give the same row results")
    captures, groups = analyze.read([compact_rows])
    require(captures[0].header["version"] == "2" and captures[0].set == "work" and len(groups) == 3,
            "compact capture parsed")
    for extra in sys.argv[1:]:
        rc, more = run([extra], "--rows")
        require(rc == 0, f"{extra}: row signatures\n" + "\n".join(rows_of(more)))

    # 2. A row that loads the wrong unit, and a missing row: --rows fails.
    swapped = os.path.join(d, "swapped.txt")
    clk = 1_100_000
    with open(swapped, "w") as f:
        f.write(header(1, "perfrows", "s", WORK))
        f.write(full(1, "sysmem", "1024x1024", "perfrows_fill_fs", 1000.0, {"cp_always": clk, "tp_l1_req": 31 * clk,
                                                                            "rb_3d_pixels": clk}, WORK))
        f.write(full(2, "sysmem", "1024x1024", "perfrows_alu_fs", 1000.0, {"cp_always": clk, "sp_fs_instr": 400 * clk},
                     WORK))
    rc, out = run([swapped], "--rows")
    require(rc == 2 and "ROW perfrows_fill_fs: FAIL limiter tex" in out and "limiter tex != px" in out,
            "a fill row limited by texturing fails:\n" + out)
    require("ROW perfrows_tex_fs: MISSING" in out and "ROW perfrows_alu_fs: PASS" in out, "missing row")

    # 2b. An sp-set row capture: no tp_l1_req, so the tex ceiling is not checked; the sp metrics are printed per row.
    sp_rows = os.path.join(d, "sp-rows.txt")
    clk = 1_100_000
    with open(sp_rows, "w") as f:
        f.write(header(2, "perfrows", "rsp1", SP, "set=sp format=compact"))
        f.write(compact(1, "sysmem", "2048x2048", "perfrows_fill_fs", 1000.0,
                        {"cp_always": clk, "rb_3d_pixels": int(34.5 * clk), "sp_fs_instr": 24 * clk,
                         "sp_quads": int(34.5 * clk / 4)}, SP, draws=1))
        f.write(compact(2, "sysmem", "1024x1024", "perfrows_tex_fs", 1000.0,
                        {"cp_always": clk, "rb_3d_pixels": int(1.6 * clk), "sp_fs_instr": 55 * clk,
                         "sp_fs_tex": 8 * clk}, SP, draws=1))
        f.write(compact(3, "sysmem", "1024x1024", "perfrows_alu_fs", 1000.0,
                        {"cp_always": clk, "rb_3d_pixels": int(0.13 * clk), "sp_fs_instr": 400 * clk,
                         "sp_fs_cflow": int(400 / 3.5 * clk)}, SP, draws=1))
    rc, out = run([sp_rows], "--rows")
    require(rc == 0 and "ROW perfrows_tex_fs: PASS limiter none (instr 13.8%, px 4.6%; 1 passes) [not in this set: tex]"
            in out, "sp rows: the tex ceiling is not in the set:\n" + out)
    require("ROW perfrows_alu_fs: PASS limiter instr" in out and "flow-control share of FS instr 28.6% [unvalidated]"
            in out and "quad lanes per pixel (1 = no helpers) 1.00 [unvalidated]" in out,
            "sp rows: the sp metrics per row:\n" + out)

    # 3. A Weather-like capture with frame lines: per-occurrence division, frames by fence, the unexplained time.
    weather = os.path.join(d, "weather.txt")
    px = 1587 * 966
    values = {"cp_always": 44_000_000, "sp_fs_instr": int(0.19 * 400 * 44_000_000), "sp_pixels": int(5.6 * px),
              "rb_3d_pixels": int(5.6 * px), "rb_blend_fp16": 4 * px, "sp_busy": int(11.5 * 44_000_000),
              "rb_busy": int(5.8 * 44_000_000)}
    post = {"cp_always": 462_000, "sp_fs_instr": 400 * 462_000, "rb_3d_pixels": px}
    with open(weather, "w") as f:
        f.write(header(2, "Weather", "w", WORK, "set=work format=full draws=none brackets=pass"))
        f.write(full(1, "gmem", "1587x966", "sky,particle_quad_frag", 40000.0, values, WORK,
                     draws=25, calls="b1/r21", fence=9, binning=(30.0, {"cp_always": 33_000})))   # before frame 1
        f.write("frame 1 kind=present fence=10 t_ms=10.0\n")
        pid = 2
        for frame in range(6):
            fence = 11 + 2 * frame
            f.write(full(pid, "gmem", "1587x966", "sky,particle_quad_frag", 40000.0, values, WORK, draws=25,
                         calls="b1/r21", fence=fence, binning=(30.0, {"cp_always": 33_000})))
            f.write(full(pid + 1, "sysmem", "1587x966", "post_process", 420.0, post, WORK, draws=1, fence=fence + 1))
            pid += 2
            f.write(f"frame {frame + 2} kind=present fence={fence + 1} t_ms={10.0 + 41 * (frame + 1):.1f}\n")
        f.write(full(pid, "sysmem", "1587x966", "post_process", 420.0, post, WORK, draws=1, fence=99))   # after the last
        f.write("summary t_s=1.0 passes=14 dropped=0\n")
        f.write("end reason=time passes=14 frames=7 dropped=3 reapplies=0->0\n")
    rc, out = run([weather])
    require(rc == 0, "weather analysed")
    require("frames: 6\n" in out and "6 frames from frame lines, 41.00 ms apart; 2 passes outside complete frames" in out,
            "frames from the frame lines:\n" + out)
    require("gmem 1587x966 sky,particle_quad_frag" in out and " 1.00       40.030 " in out,
            "one gmem pass and 40.03 ms (with binning) per frame:\n" + out)
    require("overdraw 5.60" in out, "overdraw divided per occurrence (not x7):\n" + out)
    require("FP16 blend components per pixel 4.00 (UNVALIDATED" in out, "FP16 per occurrence and marked unvalidated")
    require("SP issue (FS instructions) 75.9/clk (19% of 400)" in out, "the instruction rate against its ceiling")
    require("at no validated throughput ceiling (highest: SP issue (FS instructions) 19%)" in out,
            "Weather-like: no ceiling reached")
    require("throughput-limited by SP issue (FS instructions): 400.0/clk = 100%" in out, "post_process: issue-bound")
    require("non-idle per instance (not a bound): SP 96%, TP 0%, RB 97%" in out and "bound by" not in out,
            "busy only as non-idle")
    require("dropped lines: 3 -- INCOMPLETE" in out and "(3 lines dropped" in out, "the end line's dropped count wins")

    # 4. Without frame lines: the anchor cut says it is approximate; a gpuprof 1 summary's dropped count is reported.
    old = os.path.join(d, "old.txt")
    with open(old, "w") as f:
        f.write(header(1, "WindowServer", "d", WORK))
        for i in range(4):
            f.write(full(2 * i + 1, "sysmem", "3200x2136", "fixed_frag", 100.0, {"cp_always": 110_000}, WORK))
            f.write(full(2 * i + 2, "sysmem", "64x64", "blit", 10.0, {"cp_always": 11_000}, WORK))
        f.write("summary t_s=1.0 passes=8 dropped=50475\n")
        f.write("end reason=time passes=8 reapplies=0->0\n")
    rc, out = run([old])
    require("4 frames from no frame lines, cut at anchor 'sysmem 3200x2136 fixed_frag' (approximate)" in out,
            "anchor fallback:\n" + out)
    require("dropped lines: 50475 -- INCOMPLETE" in out, "gpuprof 1: the summary's dropped count")
    # Fences that order nothing (all zero) fall back to the anchor and say why.
    unordered = os.path.join(d, "unordered.txt")
    with open(unordered, "w") as f:
        f.write(open(old).read().replace("summary", "frame 1 kind=swap fence=5 t_ms=1\nframe 2 kind=swap fence=6 "
                                                    "t_ms=2\nsummary"))
    rc, out = run([unordered])
    require("frame lines do not order the passes (8 of 8 outside), cut at anchor" in out, "unordered fences:\n" + out)

    # 5. set=sp compact capture with a detailed pass: derived metrics, fsv, draw and drawc lines.
    sp = os.path.join(d, "sp.txt")
    clk = 1_000_000
    values = {"cp_always": clk, "sp_busy": 12 * clk, "sp_wave_ctx_cycles": 12 * 6 * clk, "sp_nonexec": 3 * clk,
              "sp_long_sync": 36 * clk, "sp_fs_instr": 80 * clk, "sp_fs_efu": 8 * clk, "sp_fs_cflow": 4 * clk,
              "sp_branch_diverge": 1 * clk, "sp_icl1_req": 1000, "sp_icl1_miss": 10, "sp_quads": 100_000,
              "rb_3d_pixels": 200_000}
    with open(sp, "w") as f:
        f.write(header(2, "Weather", "wsp1", SP, "set=sp format=compact draws=particle_quad_frag brackets=draw"))
        f.write("fsv 000000000abc name=particle_quad_frag instrs=21 nops=0 preamble=0 mov=2 cov=0 "
                "cat=10,6,0,1,3,0,0,1 loops=0 ss=1 sy=1 sstall=0 systall=4 full_regs=3 half_regs=0 max_waves=16 "
                "wave=64 constlen=8 branchstack=0 private_bytes=0 discard=1\n")
        for occurrence in range(2):
            pid = 1 + occurrence
            f.write(compact(pid, "gmem", "1587x966", "sky,particle_quad_frag", 1000.0, values, SP, draws=2,
                            calls="b0/r21"))
            for i, share in enumerate((0.25, 0.75)):
                f.write(f"draw {pid} {i} fsv=000000000abc prim=tristrip index=0 indirect=1 vertices=4 instances=300 "
                        f"blend=1 fbf=0 params=1 depth_test=0 depth_write=0 samples=1 words=40 wfi=1 wait_for_me=1 "
                        f"wait_mem_writes=1 events=1 memcpy=1\n")
                f.write(f"drawc {pid} {i} r={1000 * share:.1f}," + ",".join(
                    str(int(values[n] * share)) if n in values else "0" for n in SP) + "\n")
        f.write("end reason=time passes=2 frames=0 dropped=0 reapplies=0->0\n")
    rc, out = run([sp], "--draws")
    require(rc == 0 and "set=sp format=compact draws=particle_quad_frag" in out, "sp capture header:\n" + out)
    for metric in ("resident waves per uSPTP 6.00 [unvalidated]", "SP non-execution share of busy 25.0% [unvalidated]",
                   "long-sync share of wave cycles 50.0% [unvalidated]", "EFU share of FS instr 10.0% [unvalidated]",
                   "divergent branches per flow-control instr 0.250 [unvalidated]",
                   "SP icache L1 miss rate 1.00% [unvalidated]", "FS instr per pixel 400.0",
                   "quad lanes per pixel (1 = no helpers) 2.00 [unvalidated]"):
        require(metric in out, f"sp metric '{metric}':\n" + out)
    require("- 000000000abc particle_quad_frag: instrs 21 (nops 0), loops 0, cat 10,6,0,1,3,0,0,1" in out,
            "fsv section")
    require("    0 particle_quad_frag tristrip v=4 i=300 indirect=1 params=1 blend=1 fbf=0 z=0/0 wfi=1  250.0 us (25%)"
            in out and "    1 particle_quad_frag tristrip v=4 i=300" in out and "750.0 us (75%)" in out,
            "per-draw facts and shares:\n" + out)
print(f"analyze-gpu-profile: PASS ({checks} checks)")
