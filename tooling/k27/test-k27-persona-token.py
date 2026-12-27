#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Persona info by audit token (0202), through XNU's own persona(), token lookup and persona references."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import os
import re
import subprocess
import tempfile

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}
HERE = Path(__file__).resolve().parent
PATCH = next((HERE.parents[1] / "patches/k27").glob("0202-*.patch"))
CALLS, PROC, PERSONA, HEADER = FILES = (
    "bsd/kern/sys_persona.c", "bsd/kern/kern_proc.c", "bsd/kern/kern_persona.c", "bsd/sys/persona.h")
FLAGS = ["-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-unused-parameter",
         "-Wno-unused-variable", "-Wno-unused-but-set-variable", "-Wno-sign-compare", "-Wno-unused-value",
         "-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
# In kpersona_pidinfo_audit_token_syscall() and its lookup. Each must fail the test.
MUTANTS = (
    (CALLS, "\tif (!kauth_cred_issuser(kauth_cred_get()) && proc != current_proc()) {", "\tif (0) {"),
    (CALLS, "\tif (!kauth_cred_issuser(kauth_cred_get()) && proc != current_proc()) {\n\t\tproc_rele(proc);",
     "\tif (!kauth_cred_issuser(kauth_cred_get()) && proc != current_proc()) {"),
    (CALLS, "\tpersona = proc_persona_get(proc);\n\tproc_rele(proc);\n", "\tpersona = proc_persona_get(proc);\n"),
    (CALLS, "\tpersona = proc_persona_get(proc);\n\tproc_rele(proc);\n",
     "\tproc_rele(proc);\n\tpersona = proc_persona_get(proc);\n"),
    (PROC, "\tif (pidversion != token.val[7]) {", "\tif (0) {"),
    (HEADER, "PERSONA_OP_PIDINFO_AUDIT_TOKEN 10", "PERSONA_OP_PIDINFO_AUDIT_TOKEN 11"),
)


def function(source, name):
    return re.search(r"^[^\n]+\n" + name + r"\(.*?^}\n", source, re.M | re.S)[0]


def program(src):
    header, persona = src[HEADER], src[PERSONA]
    kernel = ["typedef enum {" + re.search(r"\tPERSONA_INVALID .*?PERSONA_TYPE_MAX[^\n]*\n", header, re.S)[0] + "} persona_type_t;"]
    kernel.append(re.search(r"^#define PERSONA_ID_NONE.*?(?=^#ifndef KERNEL$)", header, re.M | re.S)[0])
    kernel.append(re.search(r"^struct persona \{.*?^};\n", header, re.M | re.S)[0])
    kernel += re.findall(r"^#define persona_(?:lock|unlock)\(persona\).*", header, re.M)
    kernel.append("#define persona_dbg(...) ((void)0)")
    kernel += re.findall(r"^#define (?:PERSONA_MAGIC|persona_valid|persona_mkinvalid)\b.*", persona, re.M)
    kernel += [function(persona, name) for name in
               ("persona_get_locked", "persona_get", "proc_persona_get", "persona_put_and_unlock", "persona_put", "persona_proc_get")]
    kernel.append(function(src[PROC], "proc_find_audit_token"))
    calls = re.sub(r"^#\s*include[^\n]*", "", src[CALLS], flags=re.M)
    kernel.append(re.sub(r"^extern kern_return_t bank_get.*?;", "", calls, flags=re.M | re.S))
    return (HERE / "persona-token-test.c").read_text().replace("\nKERNEL_SOURCES\n", "\n" + "\n".join(kernel) + "\n")


def run(src, work):
    work.mkdir()
    (work / "host.c").write_text(program(src))
    built = subprocess.run(["clang", *FLAGS, "host.c", "-o", "host"], cwd=work, capture_output=True, text=True)
    if built.returncode:
        raise SystemExit(f"{work.name} does not compile:\n{built.stderr[:4000]}")
    return subprocess.run([work / "host"], capture_output=True, text=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("xnu", type=Path, help="read-only k27 source, before or after patch 0202")
    parser.add_argument("--parent", action="store_true", help="run the same test without 0202")
    parser.add_argument("--mutants", action="store_true", help="also prove that the test catches each broken variant")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="k27-persona-") as tmp:
        root = Path(tmp)
        tree = root / "xnu"
        for name in FILES:
            (tree / name).parent.mkdir(parents=True, exist_ok=True)
            (tree / name).write_bytes((args.xnu / name).read_bytes())
        if not args.parent and "PIDINFO_AUDIT_TOKEN" not in (tree / HEADER).read_text():
            subprocess.run(["git", "--git-dir=/dev/null", "apply", PATCH], cwd=tree, env=GIT_ENV, check=True)
        src = {name: (tree / name).read_text() for name in FILES}
        result = run(src, root / "real")
        print(result.stderr + result.stdout, end="")
        if result.returncode or not args.mutants:
            return result.returncode

        def mutant(item):
            index, (name, old, new) = item
            assert src[name].count(old) == 1, (name, old)
            return run({**src, name: src[name].replace(old, new)}, root / f"mutant{index}").returncode, new
        with ThreadPoolExecutor(4) as pool:
            escaped = [new for code, new in pool.map(mutant, enumerate(MUTANTS)) if code == 0]
        if escaped:
            raise SystemExit(f"mutants escaped: {escaped}")
        print(f"persona by audit token: {len(MUTANTS)} mutants caught")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
