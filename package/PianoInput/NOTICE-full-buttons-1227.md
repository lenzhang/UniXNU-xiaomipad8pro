### Awake key and cover interrupts (PianoInput and PianoKeyboard)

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
