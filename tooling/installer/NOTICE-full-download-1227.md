# Origin of the installer's network, downloads and progress (`tooling/installer`)

These files come from [yzddmr6/onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos) at
`8ba1bacd308cd8c9f370867ffa0f331450a854c4`, Copyright (c) 2026 yzddMr6 and contributors. Each file keeps its SPDX line and names its
source; the licence texts are in `LICENSES/`.

| File here | Source there | Licence | Adaptation |
| --- | --- | --- | --- |
| `piano-net` | `boot/installer/erhai-net` | BSD-2-Clause-Patent | names; the unit's address from `persist`, since the radio firmware reports zeros |
| `piano-self-image` | `boot/installer/erhai-self-image` | BSD-2-Clause-Patent | names |
| `udhcpc.script` | `boot/installer/udhcpc.script` | as its header | none |
| `fetch-inputs.py` | `tools/fetch-inputs.py` | GPL-2.0-only | this repository's pins; places in the IPSW read from the server; pinned digests of the pieces, and only the wrong ones fetched again |
| `transfer.py` | `tools/build-support/tablet.py` | BSD-2-Clause-Patent | the download half as a file; no FCS key digest (the archive authenticates its key and the plain image is pinned) |
| `inputs.py` | `tools/build` (`stage_file`, `checkout`) | BSD-2-Clause-Patent | files come through `transfer.py` |
| `progress.py`, `network.py` | `tools/installer/setup_server.py`, `tools/installer/tablet.py` (`latest_release`) | BSD-2-Clause-Patent | bases of the server; preview versions |
| `environment.py` | `tools/installer/tablet.py`, `boot/menu/config.py` | BSD-2-Clause-Patent | a base of the installer; entry `maint-linux`, arguments in the menu |
| `../linux-build/apple_aea.py` | `tools/apple_aea.py` | GPL-2.0-only | the later retry and its message merged in |
| `tests/test_transfer.py`, `test_piano_net.py`, `test_session_network.py`, `test_environment.py` | `tests/installer/test_network.py`, `test_erhai_net.py`, `test_tablet.py`, `tests/image/test_tablet_assembly.py` | BSD-2-Clause-Patent | over real local servers; the cases named in each header |
| `tests/test_progress_rate.py`, `test_inputs.py` | `tests/installer/test_tablet.py`, `tests/build/test_build_cache.py` | BSD-2-Clause-Patent | as above |

`fetch-inputs.py` follows GunyahVM's macOS input code (`src/gunyahvm/macos_inputs.py`) and this repository's
`tooling/k273/ipsw-members.py`.

## Revisions taken

| Commit | Subject | Here | Adaptation |
| --- | --- | --- | --- |
| `d3fd1db2a4f42b64acdaab2bb072695a539c533d` | tools: fetch the pinned Apple inputs member by member | `fetch-inputs.py` | pins from `tooling/repro/pins*.json`; ZIP geometry read from the server and checked |
| `5fbdfa6010a9f47d71b6015b433e11c5603467f5` | installer: hash the bundle before the RAM session starts | row 31 (`main.py`, `tablet.py`) | the hash before the session; on the tablet `transfer.py` checks each file as it arrives |
| `cdf557288f963c03422b0eb3cf498cf0ae332f4b` | build: fetch a pinned commit from its URL when the local cache lacks it | `inputs.py` `checkout()` | own file |
| `a57e2110e67bf8b4c53de4b1a833aa8e3d2472e0` | build: keep each pinned download in the inputs directory | `inputs.py` `stage_file()` | through `transfer.py`, so a cut download is resumed and only a whole file is kept |
| `483f77769444759005adb96c2324e799f62e4d69` | build: hash each pinned Apple member once per file | `fetch-inputs.py` `present()` | one sidecar per member instead of `.verified` |
| `38ea8c42a9431bac55d3a2cb53bb661275fa20d0` | build: fetch a pinned checkout into a sibling so a failed fetch leaves nothing | `inputs.py` `checkout()`, `tests/test_inputs.py` | own file |
| `67192047a92818fb9e92cf5e9b5c28411f61c68b` | installer: an unpublished version fetches its assets from a given base | `environment.py`, row 31 (`build-environment`) | the base is this repository's releases |
| `75e5a49bff64bcb3347a5d20e9ecc4261d844157` | installer: read erhai-net's status and pass the region as it takes them | `network.py` `online()`, `scan()` | `piano-net` |
| `1c7630336967666f524d000c7142a8e9d0aaf95f` | erhai-net: keep the control socket's reply address | `piano-net` | names |
| `347b0471bd0b8a490a1a788b04ca5b665fcbe2e5` | installer: OpenSSL providers in the image; assembly modules load at the check | `transfer.py` `preflight()`, `tests/test_transfer.py`, row 31 (`build-environment`) | names cryptography, which this repository's `apple_aea.py` loads late |
| `cada3f4f9261b7021de89e4c36d1468c0ca4008f` | installer: the download step shows while the assembly downloads | `progress.py`, `environment.py` `transferred()` | own files |
| `e6ee3fe013cd589de1d0426833959a354fda70a4` | installer-ui: a Wi-Fi error shows only with the network it came from | row 31 (`ui/ui.c`) | none |
| `c89fdbd75f8995d08df91e6697d142895dd4545b` | erhai-net: the radio keeps the firmware's regulatory domain | `piano-net` | none |
| `724158588aa732e94cee789df65a57336d17ba16` | tablet: a failed installation keeps its downloads for the next attempt | `tooling/persist/volumes/direct.py` `scratch_filesystem()`, `transfer.py` | the scratch filesystem is with the volumes |
| `9dba154c709a5b457bc83b9d90f1ff06bd835c67` | tablet: a finished install drops its scratch marker; a failed pin restarts | `tooling/persist/volumes/direct.py` `scratch_filesystem()`, `transfer.py` `download_member()` | as above |
| `0f22d68e039cd6d8cf6e794544c9f604114246f0` | tablet: the assembly reports its stages after its downloads | `transfer.py` `started()`, `progress.py` | own files |
| `fd9dc1c78b5df6459632873cf357c617e7a77a74` | installer: show the download rate of the last 10 seconds | `progress.py`, `tests/test_progress_rate.py`; row 31 (`ui/`) | own file |
| `358e6bc2e924bfd10bca3a23e64333b048b2ef17` | installer: an HTTP proxy typed on the Wi-Fi screen carries every download | `network.py`, `piano-net`, `tests/test_session_network.py`; row 31 (`ui/`) | own file |
| `282e91deea022337a7bb760a5c55632900edda69` | installer: retry Apple's decryption key, and say what is missing | `tooling/linux-build/apple_aea.py` `persistent()`, `fcs_key_pem()` | merged into the copy taken at d3fd1db2 |
| `2a72a2294a98213665f2022c0a95c946eb1ce1df` | installer: fetch installer.img before the assembly, and resume it (#578) | `environment.py`, `piano-self-image`, `transfer.py` `download()` | see `environment.py`; `installer.img` and the archives |
| `5530422a6818263d36a36e8be0aa9be994225691` | installer: read the HTTP clock date from captive.apple.com | `piano-net` `set_clock()` | none |
| `41fde04d4c6bb0d15316476abf31aff46b3aaf00` | installer: count the age of a cached answer into the clock | `piano-net` `set_clock()`, `tests/test_piano_net.py` | none |
| `827676b3d06555418bc06c50286b9da31532fecc` | installer: the shown duration counts the assembly's real time | `progress.py` | own file |
| `73d6cfa9cbcdaf5fdc07a5ee06fda7dbda638ea1` | installer: create EFI/erhai-installer before fetching env on update | `environment.py` `download_env()` | directory `EFI/UniXNU/Installer` |
| `e3919a5c3e7d012f5cb2321f6a3a731ef5f641ec` | installer: allow on-tablet Wi-Fi self-update of installer environment | `environment.py`, `network.py`, `piano-self-image`; row 31 (`ui/`) | this repository's releases and preview versions |
| `e50eb889e57b2ece6c46cb3b446c2e228c6140e4` | installer: switch environments in one rename, check releases in a thread | `environment.py`, `network.py`, `tests/test_environment.py` | menu entry `maint-linux` with its arguments in it |
| `a0e8420cfc715f0d0b6f43e7f4b22e3a449b9034` | installer: a release's files come over eight connections | `transfer.py` `Piece`, `download()`, `tests/test_transfer.py` | own file |
| `65739f14ca0638ff6f057bafe6eb867806f1d7e6` | installer: allow non-range downloads without Content-Length | `transfer.py` `Piece.take()`, `tests/test_transfer.py` | own file |
| `31a078eb7fcf5f4ee80b002f2e5d0b9d43084559` | installer: resolve source path before comparing in installer-pack | `transfer.py` `_same()`, `tests/test_transfer.py` | for every local source, not only the packer's |
| `9482002a6f48700d5a3e61f63f79c3c48984d1cf` | installer: compare the file itself, not its path | `transfer.py` `_same()`, `tests/test_transfer.py` | the file itself is compared |
| `8cbc202725c5405303e51d6f6a4baa6a322665d9` | installer: assemble in what the downloads leave of a small partition | `tooling/persist/volumes/direct.py` `workspace_of()` | with the volumes |
