# Upstream notice for full-abi-1227 (Darwin 26 descriptor and at-system-call ABI)

From [yzddmr6/onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos), read at
`8ba1bacd308cd8c9f370867ffa0f331450a854c4`:

| Upstream path | Commit | Licence | Here |
|---|---|---|---|
| `kernel/patches/xnu-12377.121.6/local/bsd-complete-darwin26-clofork-and-at-syscall-semantics.patch` and its `.license` | `d46d254b727d1f60556d5a55ee6577eb9ec80753` | APSL-2.0, `SPDX-FileCopyrightText: 2026 yzddmr6`; the header it adds is BSD-2-Clause-Patent | `patches/k273/0005-bsd-complete-darwin26-clofork-and-at-syscall-semantics.patch`, unchanged |
| `tests/kernel/test_fd_clofork.c` | `d46d254b727d1f60556d5a55ee6577eb9ec80753` | BSD-2-Clause-Patent | `tooling/k273/fd-abi/test_fd_clofork.c`, unchanged |
| `tests/kernel/test_darwin26_abi.py`, the `kernel-darwin26-abi` recipe of `tests/host-tests.toml` | `d46d254b727d1f60556d5a55ee6577eb9ec80753` | BSD-2-Clause-Patent | `tooling/k273/test_darwin26_abi.py`: Piano's patch paths and series plan, the recipe as a test case |
| `userland/abi-probe/erhai-abi-probe.c` | `81a2e7b6d607b127211fccbd81ded562c957e8a2` | BSD-2-Clause-Patent | `tooling/native/piano-abi-probe/piano-abi-probe.c`: Piano's name for its type and its directory under `/tmp` |

Copyright (c) 2026 yzddmr6 and contributors.

SPDX-License-Identifier: BSD-2-Clause-Patent

The patch: `LICENSES/APSL-2.0.txt`. The other files:

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:

1. Redistributions of source code must retain the above copyright notice,
   this list of conditions and the following disclaimer.

2. Redistributions in binary form must reproduce the above copyright notice,
   this list of conditions and the following disclaimer in the documentation
   and/or other materials provided with the distribution.

Subject to the terms and conditions of this license, each copyright holder
and contributor hereby grants to those receiving rights under this license
a perpetual, worldwide, non-exclusive, no-charge, royalty-free, irrevocable
(except for failure to satisfy the conditions of this license) patent
license to make, have made, use, offer to sell, sell, import, and otherwise
transfer this software, where such license applies only to those patent
claims, already acquired or hereafter acquired, licensable by such copyright
holder or contributor that are necessarily infringed by:

(a) their Contribution(s) (the licensed copyrights of copyright holders and
    non-copyrightable additions of contributors, in source or binary form)
    alone; or

(b) combination of their Contribution(s) with the work of authorship to
    which such Contribution(s) was added by such copyright holder or
    contributor, if, at the time the Contribution is added, such addition
    causes such combination to be necessarily infringed. The patent license
    shall not apply to any other combinations which include the
    Contribution.

Except as expressly stated above, no rights or licenses from any copyright
holder or contributor is granted under this license, whether expressly, by
implication, estoppel or otherwise.

DISCLAIMER

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDERS OR CONTRIBUTORS BE
LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
POSSIBILITY OF SUCH DAMAGE.
