## Piano application startup and shared-cache reads

Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
The following XNU patches from `yzddmr6/onepluspad-2pro-macos` are APSL-2.0
(see `LICENSES/APSL-2.0.txt`). Source and adjacent licence files were read at
`8ba1bacd308cd8c9f370867ffa0f331450a854c4`. Existing XNU notices remain in place.

- `kernel/patches/xnu-12377.121.6/local/config-build-without-the-assertions-and-boot-self-tests.patch`
  at `f8b058b55fca630ebb07d5d94625a8f60f56cf11` → `patches/k27/0190-k27-full-launch-1227-development.patch`.
  Adapted the BCM2837 context, retained Piano's KASAN and SPTM checks and
  kept the retained console's platform include independent of POST.
  The DEVELOPMENT sanitizer and tracking work in
  `kernel/patches/xnu-12377.121.6/local/config-strip-DEVELOPMENT-sanitizer-and-debug-tracking-overhe.patch`
  at `642ba9e867f04cd0588a54a058024ed120a2762f` is already covered by
  Piano 0161 and 0167. No second copy was imported.
- `kernel/patches/xnu-12377.121.6/local/vm-preserve-transient-shared-cache-page-faults.patch`
  at `53f550569498f0d5481a3b2beb739e848ed1fb51`, corrected by
  `07cedfb8756b498515f056006e7b00a2b2ce96ef` → `patches/k27/0191-k27-full-launch-1227-shared-cache.patch`.
  Retained the final fault results, cleanup and whole-slide bounds on top of
  Piano's 0002, 0009 and 0013. Empty context lines use Piano patch formatting.
  Original work by 绫猫 in `GuangYiDing/UniXNU`,
  `patches/xnu-12377/native-4k-shared-region-slide.patch` at
  `67d811218f8a00908b60cd2ec7c14b3cbdbcc68e` (APSL-2.0).
