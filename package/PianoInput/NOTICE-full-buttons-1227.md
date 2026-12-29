## Awake key and cover interrupts (PianoInput and PianoKeyboard)

From yzddmr6/onepluspad-2pro-macos, final tree
`8ba1bacd308cd8c9f370867ffa0f331450a854c4`. BSD-2-Clause-Patent unless specified.
Copyright (c) 2026, Leo Zhang and the macOS-DroidVM contributors for the
PianoInput ancestry. See `package/PianoInput/LICENSE.ErhaiButtons`,
`UPSTREAM.ErhaiButtons` and its Origin sidecar. Piano's existing notices stay in force.

- `41082ca9c8f799b64539c3b7eed0cb145a91db90` introduced
  `drivers/common/irq/Sm8750PmicIrq.h` and `drivers/common/irq/tests/pmic_irq.cpp`.
  Imported into `package/PianoInput/Sm8750PmicIrq.h` and
  `package/PianoInput/tests/pmic_irq_host.cpp` with acknowledgement restricted
  to the owned PON and GPIO6 bits.
- The same revision `41082ca9c8f799b64539c3b7eed0cb145a91db90`, moved by
  `1ba3a506533f10e7d4def3985d04cf5f81bb86a4`, supplies the key wait, proof,
  bus adapter, route and timing tests from `drivers/soc/input/ErhaiButtons/Buttons.h`,
  `drivers/soc/input/ErhaiButtons/ErhaiButtons.cpp` and
  `drivers/soc/input/ErhaiButtons/tests/buttons_host.cpp` in
  `package/PianoInput/Buttons.h`, `PianoInput.cpp` and `tests/buttons_host.cpp`.
  Piano keeps its mapping, mask before EOI, storm bound and per-key debounce,
  restores routing on park and uses its untimed wait at idle.
- `cd6e206f735c52312e5e3a6fbc28895902f51dcb` supplied shared wake slots
  in `drivers/common/irq/Sm8750Irq.h` and
  `drivers/board/erhai/keyboard/KeyboardUart.cpp`. The deadline selection in
  `Sm8750Irq.h` came from `a5be2fe9ae5f8631f6e310b462d865e67bbb52b4`.
  Adapted at `package/common/PianoIrq.h` and
  `package/PianoKeyboard/CoverIrq.h` for three TLMM pins, preexisting
  latches, software kicks and untimed waits. The keyboard source licence
  is retained in `package/PianoKeyboard/LICENSE.GENI`. The host cases from
  `drivers/soc/usb/host/common/tests/irq_host.cpp` at the slot revision
  and `41082ca9c8f799b64539c3b7eed0cb145a91db90` are adapted in
  `package/PianoKeyboard/tests/cover_worker.cpp.in`.
- `drivers/board/erhai/keyboard/ErhaiKeyboard.cpp` (GPL-2.0-only),
  `cd6e206f735c52312e5e3a6fbc28895902f51dcb`,
  `d162c78927869868d6ac1da671914107fcbd515c` and
  `835bd8ab5e776abe33957c3b1a38f6dc2a231ee7` informed the event order,
  deadlines and Hall settling in `package/PianoKeyboard/PianoKeyboard.cpp`.
  Behaviour only. Piano retains its own BSD-2-Clause-Patent WN8030 I²C
  implementation, GPIO95 sleep policy and 5/20 ms confirmation.
- `c92c5e5068831ea5205654bd64b7b371e25d7403`,
  `kernel/patches/xnu-12377.121.6/local/arm64-let-a-driver-hold-a-wake-interrupt-line-while-awake.patch`
  (APSL-2.0), supplies the ownership rule for `package/PianoInput/PianoInput.cpp`.
  Piano keeps the one permanent handler, masks and restores the route for
  its polling suspend loop, then proves the line again. Behaviour only.
- `ac71efbb86863bf91b3e5029f6abc9d68899e126`,
  `kernel/patches/xnu-12377.121.6/local/arm64-share-one-SPMI-lock-with-the-drivers.patch`
  (APSL-2.0, original licence sidecar retained), adapted to
  `patches/k27/0187-k27-full-buttons-rtc-spmi.patch` (topic and sidecar
  staged in `package/PianoInput/`). Piano already defines the driver lock
  word in the kernel. The RTC observer uses the same acquire and release
  as the existing SDAM path. No donor PMIC writes or RTC offset policy.
- `99d2b9a1c38a434be5ad628b9edae93be050b299` supplied `drivers/soc/input/ErhaiButtons/KeyCombo.h`,
  its integration in `ErhaiButtons.cpp`, and `testKeyCombo()` in
  `drivers/soc/input/ErhaiButtons/tests/buttons_host.cpp` (BSD-2-Clause-Patent,
  Copyright (c) 2026 yzddmr6 and contributors). Adapted in
  `package/PianoInput/KeyCombo.h`, `PianoInput.cpp` and `tests/buttons_host.cpp`
  with Xiaomi Pad 8 Pro's near volume key (`kKeyVolumeDown`, PMK8550 PON RESIN
  bit 6), `"piano-input-screenshots"` property change messaging, and PON read
  validity guarding alongside Piano's per-key `Debounce`.
