# Origin of `tooling/userland/account-setup`

Every file here is BSD-2-Clause-Patent (`LICENSES/BSD-2-Clause-Patent.txt`), Copyright (c) 2026 yzddmr6 and contributors, from
`yzddmr6/onepluspad-2pro-macos`, read at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`. The Piano changes carry the same licence.

| File here | Source in `onepluspad-2pro-macos` | Revisions of the parts taken |
| --- | --- | --- |
| `piano-setup-pages.sh` | `image/project-links.sh`, the Setup Assistant part | `972bd2b8372e9a31748e6fb1c43c2ed0f07f5545` |
| `account_seed.py` | `image/seed_settings.py` | see below |
| `account_seed.py`: `overlay`, `originals_script` | `image/build_volumes.py`: `overlay`, `original_settings` | `57251ca69ae894fa94869aa5df09fa1905360bf7`, `dd6ac18dae1a5615859a3aa5cd95d3149148b836`, `972bd2b8372e9a31748e6fb1c43c2ed0f07f5545` |
| `tests/test_setup_pages.py` | `tests/image/test_project_links.py`, the Setup Assistant checks | `972bd2b8372e9a31748e6fb1c43c2ed0f07f5545` |
| `tests/test_account_seed.py` | `tests/image/test_seed_settings.py` | the final file |

`image/seed_settings.py`, what each revision gave:

| Revision | Part |
| --- | --- |
| `57251ca69ae894fa94869aa5df09fa1905360bf7` | the seed itself: account record, `.AppleSetupDone`, `.skipbuddy`, automatic login |
| `cf140834de831ae59a5dcc84263727c189d6011b`, `26a6050f190755daaeb804dfb7fd804f93240553`, `53aa55681380cb7a46f9c7136afb37b822371f77` | SecureToken: kept out at first, allowed in the final record |
| `dd6ac18dae1a5615859a3aa5cd95d3149148b836` | the first account is an administrator |
| `a506f75f562077f19ff0cebefacbfa6a6428e4dc`, `de98a3311024cb4b75248d252adc098d6872e9b1` | forced screen lock settings, gone in the final file (`081890057a8858cae01757bc2566710884271719`); the tests that none come back are here |
| `e6dc5ebf475d8a5a3a8266866724c8f0547d2272` | keyboards known before the first login window |
| `1c0b1c48f6cdbade5cc0c390a89fc727afc17859`, `92ebd19f474a19e0fdafd163a92eb7124fa2aad7` | language, region, input method and time zone where the assistant is skipped |
| `693959b46934e3aa5a50d1bc13fae209bdc0b55b`, `f845de5d4f9c141f833f6e42b0b83f4c30945abb` | the rule for account names, for the recipe and for an installer's screen |
| `972bd2b8372e9a31748e6fb1c43c2ed0f07f5545` | no page list in the seed: macOS deletes it at the first start |

Piano's changes:

- The boot step is a program of its own, a task of `PianoHelper`, not a part of one long boot script. It also leaves the pages to a
  configuration profile for the same domain and to an unfinished Setup Assistant, taking its own file away again, and has
  `--remove` for the installer.
- The keyboards are the four of `piano-keyboard-type.sh`, read from there, not from a board file.
- Not taken from `seed_settings.py`, because a Piano program or another row owns it: launchd overrides (`piano-boot-quiet.sh`), the wallpaper
  (`piano-still-wallpaper`), the software update policy, the keyboard at the login window (`piano-osk`), the build time for the clock
  (`settime.sh`), the display options.
- The seed has no default account: without `user` in the recipe nobody is created.
