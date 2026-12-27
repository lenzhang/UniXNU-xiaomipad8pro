# Attribution of full-sharefs-1227 (N17: SMB, NFS and the automounter)

| Piano file | Licence | Origin |
|---|---|---|
| `tooling/kc/kc-keep.txt` (smbfs, nfs and autofs, bundle identifiers) | BSD-2-Clause-Patent upstream portions, Copyright (c) 2026 yzddMr6 and contributors | yzddmr6/onepluspad-2pro-macos `5e80a464860e6de72fb574f6da70cfad8ecb49f1`, `kernel/config/desktop-kc-keep.txt`, unchanged through `8ba1bacd308cd8c9f370867ffa0f331450a854c4` |
| `tooling/userland/piano-boot-quiet.sh` (the SMB RPC services run again after an update) | GPL-2.0-or-later, behaviour after BSD-2-Clause-Patent | the same repository at `e41017e3236349c7870912f3503ccbf500838148` and `7e91e2a7e05e0a7e426c2cd835a522e1a3b653d9`, `image/disabled-jobs` and `image/project-links.sh`. No code copied: Piano's one-time restore does the work |

The code move these kexts need is row 34's (`tooling/kc/NOTICE.full-kc-1227.md`). `netfs-fileset-features.json` and
`tests/netfs/` are Piano's own.
