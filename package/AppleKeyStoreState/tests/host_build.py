# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Host builds of AppleKeyStoreState's sources against KeyStoreHost.h, for the tests beside it."""
from pathlib import Path
import hashlib
import plistlib
import re
import shutil
import subprocess

TESTS = Path(__file__).resolve().parent
PACKAGE = TESTS.parent
PLAIN = ("-O2",)
SANITIZED = ("-O1", "-gline-tables-only", "-fsanitize=address,undefined", "-fno-sanitize-recover=all")
THREADS = ("-O1", "-gline-tables-only", "-fsanitize=thread")


def shims(work):
    """Every kernel header the sources name becomes the host double."""
    for source in [*PACKAGE.glob("*.cpp"), *PACKAGE.glob("*.h")]:
        for name in re.findall(r'#include <([\w./+]+\.h)>', source.read_text()):
            if name in ("stddef.h", "stdint.h", "string.h"):
                continue
            shim = work / "shims" / name
            shim.parent.mkdir(parents=True, exist_ok=True)
            shim.write_text('#pragma once\n#include "KeyStoreHost.h"\n')


def build(work, sources, output, flags, package=PACKAGE):
    command = ["c++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", *flags, "-I", str(work / "shims"),
               "-I", str(work), "-I", str(TESTS), "-I", str(package), *map(str, sources), "-o", str(output),
               # corecrypto (KeyStoreRefKey.h) is part of libSystem, but in no SDK library's list
               "-Wl,-undefined,dynamic_lookup", "-framework", "Security", "-framework", "CoreFoundation"]
    return subprocess.run(command, capture_output=True, text=True)


def peer(work):
    """peer.cpp without the kernel double, whose headers would stand in for the system's."""
    output = work / "peer.o"
    subprocess.run(["c++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-O1", "-c", str(TESTS / "peer.cpp"), "-o", str(output)], check=True)
    return output


def account(uid, password, iterations=1000):
    salt = hashlib.sha256(b"salt %d" % uid + password).digest()
    shadow = {"SALTED-SHA512-PBKDF2": {"entropy": hashlib.pbkdf2_hmac("sha512", password, salt, iterations, 128), "salt": salt,
                                       "iterations": iterations},
              "SRP-RFC5054-4096-SHA512-PBKDF2": {"verifier": bytes(512), "salt": salt, "iterations": 7}}
    return plistlib.dumps({"name": ["fixture"], "uid": [str(uid)], "gid": ["20"], "jpegphoto": [bytes(300)],
                           "ShadowHashData": [plistlib.dumps(shadow, fmt=plistlib.FMT_BINARY)]}, fmt=plistlib.FMT_BINARY)


def fixtures(directory, extra):
    directory.mkdir(exist_ok=True)
    for name, data in extra.items():
        (directory / name).write_bytes(data)
    records = {"alice": account(501, b"alice fixture one"), "alice-new": account(501, b"alice fixture two"),
               "bob": account(502, b"bob fixture", 1), "empty": account(503, b""), "long": account(504, b"L" * 200),
               "twice": account(506, b"twice fixture"), "bad": account(507, b"alice fixture one")[:-40]}
    for name, data in records.items():
        (directory / f"{name}.plist").write_bytes(data)
    return directory


def run(binary, phase, directory):
    # TSan's symbolizer can hang on macOS 27.2; a report then names addresses (atos, nm).
    return subprocess.run([str(binary), phase, str(directory)], capture_output=True, text=True, timeout=300, env={"TSAN_OPTIONS": "symbolize=0"})


def check(work, test, name, flags, phases, extra={}):
    built = build(work, [TESTS / each for each in test], work / name, flags)
    assert built.returncode == 0, built.stdout + built.stderr
    directory = fixtures(work / f"{name}-volume", extra)
    for phase in phases:
        ran = run(work / name, phase, directory)
        assert ran.returncode == 0, f"{name} {phase}: {ran.stdout}{ran.stderr}"


def survives(work, test, phases, number, name, file, old, new, extra={}):
    """Whether every phase passes with OLD replaced by NEW in a copy of the driver."""
    package = work / f"mutant{number}" / "AppleKeyStoreState"
    package.mkdir(parents=True)
    shutil.copytree(PACKAGE.parent / "include", package.parent / "include")
    for source in [*PACKAGE.glob("*.cpp"), *PACKAGE.glob("*.h"), *(TESTS / each for each in test)]:
        shutil.copy(source, package)
    text = (package / file).read_text()
    assert text.count(old) == 1, f"mutant {name}: text found {text.count(old)} times"
    (package / file).write_text(text.replace(old, new))
    built = build(work, [package / each for each in test], package / "test", ("-O0", "-Wno-unused"), package)
    assert built.returncode == 0, f"mutant {name} does not build: {built.stderr}"
    directory = fixtures(package / "volume", extra)
    failed = next((phase for phase in phases if run(package / "test", phase, directory).returncode), None)
    print(f"mutant {name}: {'killed in ' + failed if failed else 'SURVIVED'}", flush=True)
    return not failed
