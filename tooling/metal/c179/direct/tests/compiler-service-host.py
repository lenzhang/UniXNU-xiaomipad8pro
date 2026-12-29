#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host checks of the Direct source compiler's MTLCompilerService transport.

Builds compiler-service-host.mm over the real generated DirectSourceCompiler.inc (extract-source-compiler.py on the pinned
c179 adapter, plus DirectCompilerService.inc) and checks:
  * corpus: every Metal shader in the repository compiles through Apple's MTLCompilerService with the same bytes (or the
    same failure) as Apple's compiler library called in this process, and no MTLCompiler/GPUCompiler image enters the client;
  * weak-llvm: with an image loaded that exports weak llvm::PassManager<Module>::run and AnalysisManager<Module>::getResultImpl
    definitions that abort (Blender's liboslexec.dylib shape, pad1 Step 78), Metal source still compiles;
  * faults: a service SIGKILLed during a request is replaced and the request resent; a SIGSTOPped service costs one bounded
    request (clean "timed out" error) and the next request runs on a new instance;
  * unavailable: with no reachable service, a request fails with an error and nothing compiles in the client;
  * llvm-version: NAMDirectCompilerDevice's reported llvmVersion and the request's llvmVersion are the compiler version
    Metal.framework names and its devices report (32023 on macOS 27.2/27.3), not MTLCompiler.framework/Versions/Current
    (32024), and the real service accepts it. A harness staging the plugin for the real service must put it under
    /System/Library (the service sandbox refuses /private/tmp; run_turnmetal.dylib compiles in process).
Needs a Mac with Metal.framework's MTLCompilerService (any macOS 27 host). No tablet.
"""

import argparse
from pathlib import Path
import os
import subprocess
import sys

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

here = Path(__file__).resolve().parent
direct = here.parent
root = direct.parents[3]

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("output", type=Path)
parser.add_argument("--sanitize", choices=["address", "undefined"])
args = parser.parse_args()
work = args.output.resolve()
work.mkdir(parents=True)

subprocess.run([sys.executable, "-B", direct / "extract-source-compiler.py",
                root / "tooling/metal/c179/adapter/NativeBridgeMetalFrontend.mm", work / "DirectSourceCompiler.inc"],
               check=True)
cxx = ["xcrun", "clang++", "-arch", "arm64", "-std=c++20", "-DTEST_WAIT_MS=30000", "-O1", "-g", "-fobjc-arc", "-Wall", "-Wextra", "-Werror",
       "-Wno-unused-function", "-Wno-unused-parameter", "-Wno-unused-variable", "-Wno-sign-compare",
       "-Wno-missing-field-initializers", "-Wno-unused-but-set-variable", "-Wno-deprecated-declarations",
       f"-I{work}", f"-I{direct}", f"-I{root}/tooling/metal/direct-a830"]
if args.sanitize:
    cxx += [f"-fsanitize={args.sanitize}", "-fno-omit-frame-pointer"]
frameworks = ["-framework", "Foundation", "-framework", "Metal"]
harness = work / "compiler-service-host"
subprocess.run(cxx + [here / "compiler-service-host.mm", "-o", harness] + frameworks, check=True)
absent = work / "compiler-service-host-absent"
subprocess.run(cxx + ['-DDIRECT_COMPILER_SERVICE_NAME="com.unixnu.piano.test.no-such-compiler-service"',
                      here / "compiler-service-host.mm", "-o", absent] + frameworks, check=True)

# Weak definitions under the exact names liboslexec.dylib exports (nm -m: weak external), which abort when called.
fake_source = work / "fake-llvm.c"
fake_source.write_text("""#include <stdlib.h>
#include <unistd.h>
static void hit(void) { write(2, "FAKE-LLVM-CALLED\\n", 17); abort(); }
__attribute__((weak, visibility("default"), used)) void fake_run(void)
    __asm__("__ZN4llvm11PassManagerINS_6ModuleENS_15AnalysisManagerIS1_JEEEJEE3runERS1_RS3_");
void fake_run(void) { hit(); }
__attribute__((weak, visibility("default"), used)) void fake_result(void)
    __asm__("__ZN4llvm15AnalysisManagerINS_6ModuleEJEE13getResultImplEPNS_11AnalysisKeyERS1_");
void fake_result(void) { hit(); }
""")
fake = work / "libfake-llvm.dylib"
subprocess.run(["xcrun", "clang", "-arch", "arm64", "-dynamiclib", fake_source, "-o", fake], check=True)
exports = subprocess.run(["xcrun", "nm", "-m", fake], check=True, capture_output=True, text=True).stdout
assert exports.count("weak external") == 2, exports
flags = subprocess.run(["xcrun", "otool", "-hv", fake], check=True, capture_output=True, text=True).stdout
assert "WEAK_DEFINES" in flags, flags

corpus = sorted(str(root / name) for name in subprocess.run(
    ["git", "-C", root, "ls-files", "*.metal"], env=GIT_ENV, check=True, capture_output=True, text=True).stdout.split())
shader = root / "tooling/metal/direct-a830/kernels/matmul_tiled.metal"
env = {"PATH": "/usr/bin:/bin", "HOME": str(Path.home()), "NATIVE_METAL_NO_SHADER_CACHE": "1",
       "TMPDIR": str(work / "tmp") + "/", "TEST_SHADER": str(shader)}
(work / "tmp").mkdir()

failed = 0
def run(name, command, expect_pass=True):
    global failed
    result = subprocess.run(command, env=env, capture_output=True, text=True, timeout=600)
    (work / f"{name}.log").write_text(result.stdout + result.stderr)
    print(result.stdout, end="")
    ok = result.returncode == 0 if expect_pass else True
    if not ok:
        failed += 1
        print(f"FAIL {name}: rc={result.returncode}\n{result.stderr[-2000:]}")
    return result

run("corpus", [harness, "corpus"] + corpus)
weak = run("weak-llvm", [harness, "weak-llvm", fake])
if "FAKE-LLVM-CALLED" in weak.stderr:
    failed += 1
    print("FAIL weak-llvm: Apple's compiler called the app's weak LLVM definitions")
informational = run("in-process-weak-llvm", [harness, "in-process-weak-llvm", fake], expect_pass=False)
print(f"info in-process compile with the weak LLVM image: rc={informational.returncode}"
      f"{' (called the fake LLVM: the failing shape)' if 'FAKE-LLVM-CALLED' in informational.stderr else ''}")
run("faults", [harness, "faults"])
run("decimal", [harness, "decimal"])
run("plugin-path", [harness, "plugin-path"])
run("llvm-version", [harness, "llvm-version"])
run("unavailable", [absent, "unavailable", shader])
print("PASS compiler-service-host" if not failed else f"FAIL compiler-service-host ({failed})")
sys.exit(1 if failed else 0)
