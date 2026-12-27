# The AppleUSBXHCI ABI of one kernel collection (data only)

`abi-26C5035r-mac17j.json` is what `PianoXhciHost` (`package/PianoXhciHost`, path **A2** of `docs/drivers/usb-host.md` §5) needs in
order to be a direct subclass of the generic Apple xHCI driver of **one** kernel collection: the class's 427 virtual slots with the
PAC diversity and the symbol each slot must reach, the instance size `0xf88`, synthetic declarations for the private slots, and the
four of them the subclass implements. It holds **numbers and names only**: no Apple code, no Apple bytes, no Apple field layout.
Nothing generated from it is committed either — the declaration header `OriginalUsbXhciABI.h` is a build output under
`out/native-kexts/PianoXhciHost/`.

| Field | Value |
|---|---|
| Class / fileset | `AppleUSBXHCI` / `com.apple.driver.usb.AppleUSBXHCI` 1.2 |
| Kernel collection | macOS **27.3** build **26C5035r**, `kernelcache.release.mac17j`, our input `out/inputs/k273/kc/kc273-mac17j.bin` |
| Collection SHA-256 | `d1003b5143ffd88439b4d45b6017f587171cfe6855660bed05370a2ea5db9fe9` |
| Slots / instance size | 427 / `0xf88`; IOService prefix 272 slots; no pure virtual slot |
| Overridden slots | **292** desired power state (`XHCI_DESIRED_POWER`, diversity `0x4c77`), **395** primary interrupt (`XHCI_PRIMARY_INTERRUPT`, `0x4133`), **419** 64-bit register read (`XHCI_READ64`, `0xe26f`), **421** 64-bit register write (`XHCI_WRITE64`, `0x6089`) |
| Overridden slot of IOService | **260** `maxCapabilityForDomainState` (`0x2b52`): the collection's own is `AppleUSBHostController`'s, which ours calls on to |
| Isochronous work word | `0xf40`: bit 0 tells slot 391 (the isochronous interrupt) that completed requests wait |

One file belongs to one collection. The build picks it by the collection's SHA-256 (`xhci-abi.py select KC.bin`):

| File | Collection of `kernelcache.release.mac17j` | SHA-256 |
|---|---|---|
| `abi-26C5035r-mac17j.json` | macOS 27.3, 26C5035r | `d1003b5143ffd88439b4d45b6017f587171cfe6855660bed05370a2ea5db9fe9` |
| `abi-26C60-mac17j.json` | macOS 27.3, 26C60 | `7e467fe71f477b9ccdb9aa6381f0531cf604d407d7df9cbdf69d4e95937b109e` |
| `abi-26C91-mac17j.json` | macOS 27.3.1, 26C91 | `0c825660283362c6cfaf03a042f4d3e819d1c83d75b9d8fef980db0965157b87` |

The names, diversities, instance size and interrupter sites are the same in all three. Only the addresses move. The
routed driver text is the same in 26C60 and 26C91. The table above describes the 26C5035r file.

## Provenance

`abi-26C91-mac17j.json` is `drivers/soc/usb/host/data/usb-xhci/abi-26C91-mac17j.json` of yzddmr6/onepluspad-2pro-macos
`5b9963ced5759feaf18935c2f136b104ec93a083` (BSD-2-Clause-Patent, `.license` beside it) with our reviewed interrupter rows in place of
its counts per function. Both give the same routed text. `abi-26C60-mac17j.json` is the output of `derive` from the 26C5035r file.
The rest of this section is about the 26C5035r file.

The slot roles, the synthetic declaration names and the original bindings come from the reviewed fixture
`scripts/usb-xhci-26C5035r.json` of **UniXNU-sheng** (`unixnu-research/UniXNU-sheng`, `main`
`00ba90984e831e4c6ce30ec3d8a56e6434e9f1af`, SHA-256 `c6d7ad3855b213b794b11f5a6efc4922cc957cf6285e000ad69dac7ab661946b`,
BSD-2-Clause-Patent). That fixture pins the **same** collection SHA-256 as our 27.3 input, so it is not merely a fixture of a similar
27.3 build: it is the fixture of this exact collection, and reusing it needs no new binary analysis
(`private/host-checks/20261114-xhci/REPORT.md`, offline analysis of 2026-11-14, owner's approval of path A2 the same day).

Everything in this file was then **re-derived from our own input collection** and compared, by
`tooling/k27/xhci-abi.py check-kc out/inputs/k273/kc/kc273-mac17j.bin`: all 427 slot targets (as symbol names), all 427 PAC
diversities, the signing key (IA) and address diversification of every entry, and the instance size the class's `OSMetaClass`
constructor passes. The `slots` column with the symbol names is ours, from that read.

## How it is used, and what refuses a change

- `tooling/k27/xhci-abi.py header --out DIR` generates `OriginalUsbXhciABI.h` at build time (`build-native-piano-xhcihost.sh`).
- `xhci-abi.py check-kc KC` refuses a collection whose SHA-256, vtable or instance size is not the recorded one. The build runs it
  against `KC_BASE` **before** compiling, and reads the isochronous work word again from the collection's own
  `manuallyProcessInterrupts` (whose first call has to reach the kernel's `_OSBitOrAtomic`, directly or through its import stub), so a new macOS seed stops the A2 build instead of producing a collection that links and
  then traps (the collection builder's own vtable check compares inherited targets only: not diversities, not the slot count, not
  the instance size).
- `xhci-abi.py check-object OBJECT.o` refuses a compiled subclass whose vtable is not exactly the original's 427 slots, whose
  entries are not IA + address-diversified with the original diversities, or which implements any slot other than 260, 292, 395, 419 and 421.
- `xhci-abi.py self-test` (also run by the build) proves on synthetic objects that those gates refuse a changed diversity, an added
  virtual method, a stolen slot, a missing slot, another signing key, an unsigned pointer, a foreign binding, and a changed
  collection.

For a new pinned collection with the same ABI, run
`xhci-abi.py derive TARGET.bin --sha256 PIN --out data/usb-xhci/abi-BUILD-mac17j.json`. Derivation checks the fileset owner, slot
count, every target symbol and PAC setting, the instance size and the reviewed interrupter sites before it writes the target's
addresses and routed text hash. The builds then find the file by themselves. A change in the ABI requires its own reviewed fixture.

## Transfer completion routing

The SM8750 host nub exposes interrupter 0 on SPI 133. The donor's control, bulk, interrupt and sparse requests target interrupter
1, and its isochronous requests target interrupter 2. The collection build uses `xhci-abi.py route-ir0 KC.bin --out OUT.bin` to
route their transfer TRBs to interrupter 0 before linking.

`interrupter_routing.sites` records the disassembly review for each prepare method. Each row gives the offset from the method
entry, instruction pattern kind, original and replacement words in hexadecimal, and the role of the site. The tool discovers
sites by instruction pattern and checks each result against these rows and the routed `__TEXT_EXEC` SHA-256. The routing check
uses the driver text and its symbols. Repacking the enclosing collection does not by itself require new routing data.

For a new donor, run `xhci-abi.py route-ir0 KC.bin --dry-run` and disassemble the candidates at the reported addresses. Review
their stores or call arguments and the other request producers before recording the new rows and routed hash in the selected
ABI fixture. The dry run shows eight instruction words on either side of each candidate and writes no file. Keep donor files and
disassembly listings local.

## Isochronous completions

Apple's driver finishes isochronous transfers in two steps. The primary interrupt (slot 395) takes the transfer events and marks
the requests complete; the isochronous interrupt (slot 391) hands them to their clients, and only when bit 0 of the word at
`isochronous_work` is set. On a Mac interrupter 2 sets that bit. Here every event arrives on interrupter 0, so without help a sound
card plays its first queue of requests, about one second, and stops.

`PianoXhciHost` overrides slot 395: the original, then the bit, then slot 391, on the same work loop pass. This is what the
driver's own `manuallyProcessInterrupts` (slot 397) does. The hand-over does nothing when no isochronous request is complete.

The override and `package/PianoXhciHost/tests/isochronous_completion.py` are adapted from yzddmr6/onepluspad-2pro-macos
`8a23d1c11b95ffafcf94838780212e0745eab81f` (BSD-2-Clause-Patent). The test runs the driver's code from a linked collection in an emulator
(`pip install unicorn`): `isochronous_completion.py KC.bin`, with the `KC.natives.json` that the link writes beside it.
