## Piano application startup and shared-cache reads

Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
The following XNU patches from `yzddmr6/onepluspad-2pro-macos` are APSL-2.0
(see `LICENSES/APSL-2.0.txt`). Source and adjacent licence files were read at
`8ba1bacd308cd8c9f370867ffa0f331450a854c4`. Existing XNU notices remain in place.

- `kernel/patches/xnu-12377.121.6/local/config-build-without-the-assertions-and-boot-self-tests.patch`
  at `f8b058b55fca630ebb07d5d94625a8f60f56cf11` → `patches/k27/0187-k27-full-launch-1227-development.patch`.
  Adapted the BCM2837 context and retained Piano's KASAN and SPTM checks.
  The DEVELOPMENT sanitizer and tracking work in
  `kernel/patches/xnu-12377.121.6/local/config-strip-DEVELOPMENT-sanitizer-and-debug-tracking-overhe.patch`
  at `642ba9e867f04cd0588a54a058024ed120a2762f` is already covered by
  Piano 0161 and 0167. No second copy was imported.
