# Attribution: macOS release compatibility through 27.3.1 (full-capability-1227)

Adapted from **yzddmr6/onepluspad-2pro-macos** (https://github.com/yzddmr6/onepluspad-2pro-macos), read at
`8ba1bacd308cd8c9f370867ffa0f331450a854c4`. Copyright (c) 2026 yzddMr6 and contributors. Changes: Copyright (c) 2026 Leo Zhang.
No Apple code, header or file is copied: the data names sizes, slots, symbols and digests of Apple's collections.

| Commit | Upstream path | Licence | Destination | Adaptation |
|---|---|---|---|---|
| `1fc9d07aac36b02e5de04624e9c4199b12de6b16` | `kernel/patches/xnu-12377.121.6/local/codesign-pass-exec-and-the-caller-in-launch-constraint-data.patch` | APSL-2.0 | `patches/k273/0004-amfi-launch-constraint-data.patch` | the process 1 test for launchd and the three getter exports; the facts are sampled where Piano's `posix_spawn` and `__mac_execve` begin |
| `32dd3f3aa3feb5898348557e3fd820306dcef00a` | `kernel/patches/xnu-12377.121.6/local/libkern-support-signed-macos-block-descriptors.patch`, 2026 lateautumn233 | APSL-2.0 | `patches/k27/0155-k27-macos-block-descriptors-and-desktop-sizing.patch` (taken before this change from `e96b233`) | unchanged here; `tooling/k27/test-block-descriptors.py` is our own test of it |
| `5b9963ced5759feaf18935c2f136b104ec93a083` | `drivers/soc/usb/host/data/usb-xhci/abi-26C91-mac17j.json`, `pins/apple.lock.toml` | BSD-2-Clause-Patent | `data/usb-xhci/abi-26C91-mac17j.json`, `tooling/repro/pins-26c91.json` | Piano's reviewed interrupter routing added; the member names, sizes and digests in Piano's pins schema |
| `90c912a6c7b5e308eb7cd4256be866a5502261fb` | `tools/build-support/decompress-kernelcache.py`, `tests/build/test_desktop_collection.py` | BSD-2-Clause-Patent | `tooling/k273/decompress-kernelcache.py`, `tooling/k27/test-xhci-abi-data.py` | the digest comes from the caller; the test covers every pins document instead of one build |
| `a8490c70d6b502d6d148b32b1f0670c65bc0115f`, `70d5e7dd6bd35ec5ce96b14bdfc5ac7e10610bbc` | driver comments naming 26C62 and 26C91 | BSD-2-Clause-Patent | none | read for the layouts they say were compared; no text taken |
