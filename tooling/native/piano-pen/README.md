# piano-pen

- `piano-pen-agent` runs in the user's session (PianoHelper's Aqua task): the panel does not look for the pen while it lies on its charger (a lift counts after a second, so a short loss of the magnets changes nothing), and the cursor goes to the panel when the pen comes near it. While a Focus Pen Pro is connected it runs `piano-pen-pair keep`, the pen's radio setup, and tells it when the pen is lifted or docked and when the display goes off.
- `piano-pen status|on|off` shows how far the pen got, or keeps the user's choice. "numbers MISSING": the touch driver has no numbers of this tablet's panel, so the pen cannot write.
- `piano-pen numbers FILE` (root) hands the touch driver those numbers. `piano-update boot` does it at each start with the file the installer put on the EFI partition ([stylus.md](../../../docs/drivers/stylus.md)).

Pairing: Piano Monitor, Touch & Keyboard, "Stylus" ([piano-pen-pair](../piano-pen-pair/README.md)). `tests/run-tests.sh` runs both over a made-up registry. The driver's side: [stylus.md](../../../docs/drivers/stylus.md).

## PEN1 · One annotated Piano observation

[pen1.svg](pen1.svg) is a 3200 × 2136 target in **physical panel pixels**, top edge up with the cover docked. It contains no scripts, external assets or capture code. Use it in a blank drawing layer with a known canvas-to-panel transform. Record the actual viewport, scale, offset and display rotation. A resized screenshot by itself supplies no absolute reference.

1. Mark the idle interval, then hover, touch upright and lift at A through K in order. Use only the eight blue perimeter crosses for alignment. Hold E, J and K out of any fit. Keep the actual tip locations and timing independent of the estimated cursor. Mark an obscured or missed target as missing.
2. At y = 1512 move from P0 to P6 in one pass. The X positions are 160, 640, 1120, 1600, 2080, 2560 and 3040. Hover, touch lightly leaning right, press medium leaning left, press firmly upright, ease to medium leaning down, ease to light leaning up, lift and leave. Use ordinary writing force. Record the observed shaft directions and independently measured angles if available. A cue alone establishes neither degrees nor force.
3. In the same record, note lower and upper button press/release separately during hover if available. Rest a palm and move a separate finger. Record any actual tool switch, cancel, sleep and return to finger-only login without capturing login content. Leave unobserved cases open.

Keep timestamped source evidence private. Link each target window to the same session and clock across scan acknowledgement, panel supplier, calibration profile, SPI transport counter, matrix number, both checksum results, quarter, raw tip/ring planes, coordinate and ring validity, solved portrait axes, HID report ownership and framing, force, usage, tablet events and visible marks. Record timing uncertainty. Exclude identifiers, pairing data, unrelated input and writing. Never commit calibration or traces. Driver counters alone cannot reconstruct this record.

Compare predicted and independently marked panel pixels at E, J and K. Record signed dx/dy, radial error, measurement uncertainty and missing windows separately. Check axis direction, force ordering and one balanced contact. A visible mark in hover or a second cursor is a failure. The host fixtures in `package/PianoTouch/tests` (`stylus_hid_host.cpp`, `pen_delivery_host.cpp`) use a made-up panel and pen. They exercise the transforms and the stroke without measuring the panel or proving app delivery.

SPDX-License-Identifier: BSD-2-Clause-Patent. See [PianoTouch LICENSE](../../../package/PianoTouch/LICENSE).
