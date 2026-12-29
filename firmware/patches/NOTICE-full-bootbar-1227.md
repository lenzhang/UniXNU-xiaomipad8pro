### Piano boot framebuffer handoff

- [yzddmr6/onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos),
  BSD-2-Clause-Patent ([licence](../../LICENSES/BSD-2-Clause-Patent.txt)).
  Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
  Its NOTICE credits UniXNU/DarwinBoot
  `8544957e04bdc43e2aac9243764ac16979f15c42`,
  Copyright (c) 2026, DarwinBoot contributors (BSD-2-Clause-Patent).
- `tools/build` at `56e984648eacfa4324c1fcfbec955e6fbd88ef0c`
  selects graphics for desktop startup. Piano retains the equivalent daily ESP
  and desktop RAM settings in `tooling/persist/build-esp.py` and
  `tooling/k27/build-desktop-images.sh`.
- `boot/darwin/DarwinBoot/Entry.S` and `boot/darwin/DarwinLoader.c`
  at `29db1858f10b20817ff7efae64761a4c938a38db`, as retained at
  `8ba1bacd308cd8c9f370867ffa0f331450a854c4`. Piano keeps the video
  descriptor in boot_args and the existing four-argument entry, with a
  separate entry for extra RAM. The deletion of diagnostic painting is
  adapted in `firmware/patches/darwinboot/0013-DarwinBoot-preserve-boot-picture.patch`
  and `firmware/patches/mu-silicium/0004-preserve-boot-picture-padding.patch`.
  The installed logo or ring replaces the picker within the visible GOP width.
  Padding and the entire frame at kernel entry are preserved.
