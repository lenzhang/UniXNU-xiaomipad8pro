## N63 · Native driver identifiers and console records

Source [yzddmr6/onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos) at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`. The following changes use BSD-2-Clause-Patent except for the APSL-2.0 kernel patch.

* `fca7e164875409a0481907bffda6436acebf2af5` — `tools/build-support/kc/kc-build.py` and `tests/collection/test_native_uuid.py` → `tooling/kc/kc_prelink.py`, `tooling/kc/kc-build.py` and `tooling/kc/tests/test_native_uuid.py`. Use Piano’s native header writer, segment order, kmod layout, pointer list and synthetic object fixture. Both UUID consumers use the same linked result.
* `51393eeb3ad14939e3e0c4823488e025b998e46d` — `drivers/common/log/LogLine.h` and `drivers/common/log/tests/log_line.cpp` → `package/PianoVideo/LogLine.h` and `package/PianoVideo/tests/log_line.cpp`. Use a local include and the Piano namespace.
* `ae65696dbc5ba0dfd2616354b4b744e920e3a92c` and `641a229e67e459bf1c568de4714cedf06a32119a` — `drivers/soc/video/{VideoBringup,VideoSmmu,VideoOps}.h` → same headers in `package/PianoVideo/`. Retain Piano's two context banks, sticky first fault and sync timeout evidence. Remove the per-store trace.
* `155b6a862957a03e4f26116e13e943a7cee459ad` — `drivers/soc/video/{VideoBringup,VideoFirmware,VideoHfi,VideoOps,VideoPower,VideoRpmh,VideoSession,VideoSmmu}.h` and `drivers/soc/video/tests/{bringup_host,direct_host,session_host,stream_host}.cpp` → corresponding `package/PianoVideo/` headers and tests including `VideoArena.h`, `VideoEncodeSession.h`, `tests/arena_pages_host.cpp` and `tests/full_log_core.cpp`. Use Piano's existing playback detail control, register model, queue transcript and firmware debug buffer.
* `9c992f06f6f22175b5aa57d80136b499ead59ba6`, `155b6a862957a03e4f26116e13e943a7cee459ad` and `7e4818395d59cb03a471d2f96e65988759d3f630` — `drivers/soc/video/Sm8750Video.cpp`, `drivers/soc/video/vt/{Sm8750VideoVTHost,Sm8750VideoVTParavirt,Sm8750VideoVTEncHost}.cpp`, `drivers/soc/video/VideoBringup.h`, `drivers/soc/video/VideoSession.h` and `drivers/soc/video/tests/{stream_host,vt_enc_host_session}.cpp` → `package/PianoVideo/PianoVideo.cpp`, `vt/{PianoVideoVTHost,PianoVideoVTParavirt}.cpp`, `vt/PianoVideoVTEncoder.h`, `VideoBringup.h`, `VideoSession.h` and host fixtures under `package/PianoVideo/tests/`. Copyright (c) 2026 OnePlus Pad 2 Pro macOS Port Contributors. Split native and VT messages. Preserve per-session results, refusals and startup failures using Piano's owner, encoder and client accounting.
* `9b2322938c7506d9e78bb9fc5c4ef1160293f4bc` and `0956dd10b5876157e260d8e8125748e267a17bc2` — `kernel/patches/xnu-12377.121.6/local/arm64-keep-the-panic-string-and-the-console-before-it-across.patch` and its `.license` → `patches/k27/0192-k27-n63-panic-calls.patch` and its `.license` (APSL-2.0, Copyright 2026 yzddmr6). Keep the checked frame walk and unslid addresses in Piano's existing BEGIN slot. `tests/kernel/test_panic_record.c` → `tooling/k27/piano-panic-record/test_full_log_calls.py` (BSD-2-Clause-Patent). Exercise the caller and truncation cases at Piano's record size.

```text
Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.

SPDX-License-Identifier: BSD-2-Clause-Patent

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
```
