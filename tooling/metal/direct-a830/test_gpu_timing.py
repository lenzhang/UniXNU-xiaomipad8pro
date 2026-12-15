# SPDX-License-Identifier: MIT
"""Compare complete primary IBs in fresh processes and check fence-retired samples."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def run(setting, fold, directory):
    path = directory / "timing.tsv"
    path.unlink(missing_ok=True)
    env = dict(os.environ, PIANO_DIRECT_PIPELINE_DISPATCHES="1", PIANO_DIRECT_UCHE_BARRIER="turnip",
               PIANO_DIRECT_GPU_TIMING_OUT=str(path), PIANO_DIRECT_ISOLATE_KERNELS="")
    for var, option in [("PIANO_DIRECT_GPU_TIMING", setting), ("PIANO_DIRECT_FOLD_TILE_EXPORTS", fold)]:
        if option is None:
            env.pop(var, None)
        else:
            env[var] = option
    mode = setting if setting in ("1", "2") else "0"
    proc = subprocess.run([*sys.argv[1:], mode, str(int(fold == "1"))], env=env, text=True, capture_output=True)
    if proc.returncode:
        raise RuntimeError(proc.stderr)
    if mode == "0":
        assert not path.exists() and "direct-gpu-timing" not in proc.stderr
        return proc.stdout
    text = path.read_text()
    assert text in proc.stderr
    summary, columns, row = text.splitlines()
    totals = dict(item.split("=") for item in summary.split("\t")[1:])
    shader = dict(zip(columns.split("\t"), row.split("\t"), strict=True))
    assert totals["ib_count"] == totals["completed"] == "4"
    assert totals["invalid"] == totals["skipped"] == "0"
    assert float(totals["inter_ib_gap_ms"]) == 0.33
    assert float(totals["span_ticks"]) / 19200 == float(totals["span_ms"])
    assert float(totals["cche_issue_ms"]) == 0.04
    assert shader["launches"] == "28"
    assert float(totals["shader_ms"]) == float(shader["total_gpu_ms"]) == 0.56
    assert float(shader["p50_us"]) == (40 if mode == "1" else 20)
    assert float(shader["mean_us"]) == (70 if mode == "1" else 20)
    assert float(shader["max_us"]) == (100 if mode == "1" else 20)
    assert int(shader["measured_groups"]) == (8 if mode == "1" else 28)
    assert int(shader["pipelined_group_launches"]) == (28 if mode == "1" else 0)


with tempfile.TemporaryDirectory(dir=".") as tmp:
    directory = Path(tmp).resolve()
    default = run(None, None, directory)
    assert default == run("0", "0", directory) == run("invalid", "yes", directory)
    run("1", "1", directory)
    run("2", "0", directory)

    # Exercise the native-style endpoint stream for short and growing IBs.
    for mode in ("0", "1", "2"):
        env = dict(os.environ, PIANO_DIRECT_GPU_TIMING=mode, PIANO_DIRECT_FOLD_TILE_EXPORTS="0")
        subprocess.run([*sys.argv[1:], mode, "0", "composition"], env=env, check=True,
                       capture_output=True, text=True)
