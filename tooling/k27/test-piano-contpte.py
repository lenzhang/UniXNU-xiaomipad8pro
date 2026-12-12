#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host experiment only. Exercise staged XNU leaf writers on synthetic PTEs."""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile


def extract(xnu):
    reg = (xnu / "osfmk/arm64/proc_reg.h").read_text()
    pmap = (xnu / "osfmk/arm/pmap/pmap.c").read_text()
    data = (xnu / "osfmk/arm/pmap/pmap_data.h").read_text()
    vm = (xnu / "osfmk/vm/vm_resident.c").read_text()
    constants = []
    for name in ("ARM_PTE_EMPTY ARM_PTE_COMPRESSED_MASK ARM_PTE_COMPRESSED ARM_PTE_TYPE_VALID "
                 "ARM_PTE_TYPE_MASK ARM_PTE_PAGE_MASK ARM_PTE_AF ARM_PTE_NG ARM_PTE_HINT "
                 "ARM_PTE_PNX ARM_PTE_NX ARM_PTE_WIRED ARM_PTE_WRITEABLE ARM_PTE_AP(x) "
                 "ARM_PTE_SH(x) AP_RWRW AP_RORO AP_RONA AP_RWNA ARM_PTE_APMASK SH_OUTER_MEMORY").split():
        match = re.search(r"^#define\s+" + re.escape(name) + r"\s+.*$", reg, re.M)
        if not match:
            raise ValueError(f"missing {name} in proc_reg.h")
        constants.append(match[0])
    for name in ("PP_ATTR_MODIFIED", "PP_ATTR_REFERENCED", "PP_ATTR_MODFAULT"):
        match = re.search(r"^#define\s+" + name + r"\s+.*$", data, re.M)
        if not match:
            raise ValueError(f"missing {name} in pmap_data.h")
        constants.append(match[0])
    entries = re.search(r"^#if __ARM_16K_PG__\n#define ARM_PTE_HINT_ENTRIES\s.*?^#else\n"
                        r"(#define ARM_PTE_HINT_ENTRIES\s+[^\n]+)", reg, re.M | re.S)
    if not entries:
        raise ValueError("missing 4K hint geometry")
    constants.append(entries[1])
    bodies = []
    for name in ("write_pte_fast", "pte_set_wired", "pmap_enter_pte"):
        match = re.search(r"^static (?:inline )?(?:void|bool)\n" + name + r"\([^;]*?\n\{.*?^\}",
                          pmap, re.M | re.S)
        if not match:
            raise ValueError(f"missing {name} in pmap.c")
        bodies.append(match[0])
    fault = []
    for source, name, result in [(pmap, "pmap_construct_pte", "pt_entry_t"),
                                 (vm, "vm_page_grab_from_cpu", "vm_page_t"),
                                 (vm, "vm_page_grab_prime", "void")]:
        match = re.search(r"^" + name + r"\([^;]*?\n\{.*?^\}", source, re.M | re.S)
        if not match:
            raise ValueError(f"missing {name}")
        fault.append(f"static {result}\n{match[0]}")
    return "\n".join(constants), "\n".join(bodies), "\n".join(fault)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("xnu", type=Path)
    args = parser.parse_args()
    tests = Path(__file__).with_name("piano-contpte")
    with tempfile.TemporaryDirectory() as tmp:
        folder = Path(tmp)
        constants, bodies, fault = extract(args.xnu)
        (folder / "pte-bits.h").write_text(constants + "\n")
        (folder / "pte-writers.h").write_text(bodies + "\n")
        (folder / "fault-path.h").write_text(fault + "\n")
        for flags in [["-O2"], ["-O1", "-g", "-fsanitize=address,undefined",
                               "-fno-sanitize-recover=all"]]:
            for name in ("host", "fault-around", "fault-path"):
                binary = folder / name
                subprocess.run(["clang", "-std=c11", "-Wall", "-Wextra", "-Werror", *flags,
                                "-I", folder, tests / (name + ".c"), "-o", binary], check=True)
                subprocess.run([binary], check=True)


if __name__ == "__main__":
    main()
