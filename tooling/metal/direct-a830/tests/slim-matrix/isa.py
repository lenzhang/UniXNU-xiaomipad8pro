#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Count what ir3 emits for the products of products.metal.

usage: isa.py ISA-TOOL STRICT.metallib FAST.metallib [--check]

One line per kernel, math mode and threadgroup size. --check fails when a product on whole waves
exchanges more than its twenty cells, loops over lanes, uses threadgroup or private memory of its
own, or selects more than putting the cells in order takes.
"""
import concurrent.futures
import pathlib
import re
import subprocess
import sys
import tempfile
import os

KERNELS = ["mac_f32", "mac_f16", "mac_bf16", "mac_f16_f32", "mac_bf16_f32", "mac_f32_f16",
           "mac_padded", "mac_turned", "mac_authored", "mac_scaled", "mac_live", "mac_chain", "mac_local"]
STATS = ["instrs", "nops", "ss", "sy", "sstall", "systall", "full_regs", "half_regs", "max_waves",
         "loops", "stp", "ldp", "pvtmem_bytes"]


def compile_one(job):
    tool, mode, library, kernel, threads = job
    with tempfile.TemporaryDirectory() as directory:
        done = subprocess.run([tool, library, kernel, str(threads)], capture_output=True, text=True,
                              env={**os.environ, "PIANO_DIRECT_DUMP_ISA": directory})
        if done.returncode:
            return job, None, done.stderr.strip()
        stats, = pathlib.Path(directory).glob("*.stats")
        isa, = pathlib.Path(directory).glob("*.isa")
        stats, dump = stats.read_text(), isa.read_text(errors="replace")
    row = {k: int(re.search(rf"^{k}=(\d+)", stats, re.M)[1]) for k in STATS}
    row["shfl"] = len(re.findall(r"\bshfl\.", dump))
    row["sel"] = len(re.findall(r"\bsel\.", dump))
    row["mad"] = len(re.findall(r"\bmad\.", dump))
    row["local"] = len(re.findall(r"\b(?:ldl|stl)\w*\.", dump))
    row["bar"] = len(re.findall(r"\bbar\b", dump))
    row["shared"] = int(re.search(r"shared=(\d+)", done.stdout)[1])
    return job, row, dump


def main():
    tool, strict, fast = sys.argv[1:4]
    check, keep = "--check" in sys.argv, os.environ.get("ISA_KEEP")
    jobs = [(tool, mode, library, kernel, threads)
            for mode, library in (("strict", strict), ("fast", fast))
            for kernel in KERNELS for threads in (32, 64)]
    columns = ["shfl", "sel", "mad", "local", "bar", "shared"] + STATS
    print("mode kernel threads " + " ".join(columns))
    bad = []
    with concurrent.futures.ThreadPoolExecutor(4) as pool:
        for (_, mode, _, kernel, threads), row, text in pool.map(compile_one, jobs):
            name = f"{mode} {kernel} {threads}"
            if row is None:
                bad.append(f"{name}: {text}")
                print(name, "FAILED")
                continue
            if keep:
                pathlib.Path(keep, f"{mode}-{kernel}-{threads}.txt").write_text(text)
            print(name, *(row[c] for c in columns))
            if threads == 32:
                continue  # half a wave: the emulated tier's scratch, reported only
            products = 4 if kernel == "mac_chain" else 1
            limits = {"shfl": 20 * products, "loops": 0, "stp": 0, "ldp": 0, "pvtmem_bytes": 0}
            if kernel != "mac_local":
                limits["shared"] = limits["local"] = 0
            if kernel == "mac_live":
                # Eight cells ordered at the end, and four selections by the guard of each read.
                limits["sel"] = {"fast": 24, "strict": 64}[mode] + 10 * 4
            else:
                # The product's own (products.rs counts them), and up to 28 for the bounds of its
                # loads and stores, 12 for those of each further product.
                limits["sel"] = {"fast": 14, "strict": 40}[mode] * products + 28 + 12 * (products - 1)
            bad += [f"{name}: {k} is {row[k]}, more than {most}" for k, most in limits.items() if row[k] > most]
    if check and bad:
        sys.exit("\n".join(bad))


if __name__ == "__main__":
    main()
