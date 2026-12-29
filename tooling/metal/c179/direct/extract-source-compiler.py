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
    # Its own large stack is replaced by one that a timed-out caller can leave (DirectCompilerStack.inc, for the GL compiler).
    start = compiler.index("// The compiler was written")
    end = compiler.index("// A request's reply", start)
    compiler = compiler[:start] + '#include "DirectCompilerStack.inc"\n' + compiler[end:]
    # Requests go to Apple's MTLCompilerService (DirectCompilerService.inc), so the pinned in-process request goes.
    # What stands between the function before it and the request is the request's own.
    start = compiler.rindex("\n}\n", 0, compiler.index("static NSData *codeGenRequest(uint32_t type,")) + 3
    end = compiler.index("// Metal source, request 13:", start)
    compiler = compiler[:start] + '#include "DirectCompilerService.inc"\n' + compiler[end:]
    begin = text.index("static NSData *metallibFunctionBitcode(")
    end = text.index("static NSData *functionBitcode(", begin)
    output.write_text(compiler + "\n" + text[begin:end])


if __name__ == "__main__":
    main()
