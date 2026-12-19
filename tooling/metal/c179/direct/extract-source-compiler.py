#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Reuse the pinned c179 Metal source compiler without linking its Vulkan frontend."""
from pathlib import Path
import sys


def main():
    source, output = map(Path, sys.argv[1:])
    text = source.read_text()
    begin = text.index("typedef void (^NBCodeGenReply)")
    end = text.index("static NSError *nbError(", begin)
    compiler = text[begin:end]
    # These counters are reported by the legacy runtime, which is not linked here.
    telemetry = (
        "static std::atomic<uint32_t> gStitchMade,gStitchFailed;",
        "  gCompileCached++;",
        "  const uint64_t compileBegan=nowUs();",
        "  gTimeCompile.add(compileBegan);",
    )
    for line in telemetry:
        compiler = compiler.replace(line + "\n", "")
    compiler = "\n".join(line for line in compiler.split("\n") if "GLOG(" not in line)
    if "[[clang::no_destroy]] static std::mutex lock;" not in compiler:
        lock_decl = " static std::mutex lock;\n"
        if compiler.count(lock_decl) != 1:
            raise RuntimeError(f"expected 1 codeGenRequest mutex declaration, found {compiler.count(lock_decl)}")
        compiler = compiler.replace(lock_decl, " [[clang::no_destroy]] static std::mutex lock;\n", 1)
    # A detached request may outlive its caller. Copy its input and let the
    # large-stack job hold the serialization lock until the compiler returns.
    start = compiler.index("// The compiler was written")
    end = compiler.index("// A request's reply", start)
    compiler = compiler[:start] + '#include "DirectCompilerStack.inc"\n' + compiler[end:]
    for old, new in (
        ("static std::mutex lock;", "static std::timed_mutex lock;"),
        ("std::lock_guard<std::mutex> guard(lock);",
         "NSData *input=[NSData dataWithBytes:request.data() length:request.size()];"),
        ("onLargeStack(^{build(service,nullptr,type,request.data(),request.size(),",
         "if(!onLargeStack(lock,^{build(service,nullptr,type,input.bytes,input.length,"),
        ("});});\n }\n if(!called)", '});})){*failure=@"Metal compiler timed out";return nil;}\n }\n if(!called)'),
    ):
        if compiler.count(old) != 1:
            raise RuntimeError(f"unexpected Direct compiler fragment: {old}")
        compiler = compiler.replace(old, new)
    # Requests go to Apple's MTLCompilerService (DirectCompilerService.inc); the pinned in-process compiler stays as
    # its fallback for a system where the service cannot be reached.
    for old, new in (
        ("static NSData *codeGenRequest(uint32_t type,", "static NSData *codeGenRequestInProcess(uint32_t type,"),
        ("// Metal source, request 13:", '#include "DirectCompilerService.inc"\n// Metal source, request 13:'),
    ):
        if compiler.count(old) != 1:
            raise RuntimeError(f"unexpected Direct compiler fragment: {old}")
        compiler = compiler.replace(old, new)
    begin = text.index("static NSData *metallibFunctionBitcode(")
    end = text.index("static NSData *functionBitcode(", begin)
    output.write_text(compiler + "\n" + text[begin:end])


if __name__ == "__main__":
    main()
