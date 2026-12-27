// SPDX-License-Identifier: BSD-2-Clause-Patent
// Piano's pen dock: pins, bus and the Hall sensors that say a pen sits on the coil the right way round.
// Takes the place of the donor's generated ErhaiPenChargerBoard.h. Values: linux-sm8750-piano
// 7f8d6bedde479a01f4a05d6d0581b43c7fd20a01 arch/arm64/boot/dts/qcom/sm8750-xiaomi-piano.dts, node pen-transmitter@38 on i2c13 and
// its pin states, and drivers/power/supply/sc96231_charger.c for the Hall rule (facts only).
#pragma once
#include <stdint.h>

namespace pianopen {

constexpr uint64_t kTlmm = 0x0f100000;
constexpr uint8_t kI2cAddress = 0x38;
constexpr unsigned kI2cPins[2] = {20, 21};    // SDA, SCL (qup2_se5; no clock-frequency: 100 kHz)
constexpr unsigned kIrqGpio = 78;             // falling edge, pull-up
constexpr unsigned kEnableGpio = 14;          // active high, low while off
constexpr unsigned kLowPowerGpio = 99;        // held high

// Active low. N3 and N4: the pen's two seats. S3, S4: the pen turned round. PPE: the pen on the edge beside the coil.
enum : unsigned { kHallN3, kHallN4, kHallS3, kHallS4, kHallPpeN, kHallPpeS, kHalls };
constexpr unsigned kHallGpios[kHalls] = {200, 196, 201, 197, 55, 59};
// The keyboard folded over the front (the lid sensor, PianoKeyboard's pin: read here, never configured) and the back.
constexpr unsigned kKeyboardFrontGpio = 80;
constexpr unsigned kKeyboardBackGpio = 11;

// true = magnet present. The folded keyboard's magnets reach S4, so S4 says nothing while it is folded either way.
inline bool hallDocked(const bool hall[kHalls], bool keyboardFront, bool keyboardBack)
{
    const bool misplaced = hall[kHallS3] || hall[kHallPpeN] || hall[kHallPpeS] ||
                           (hall[kHallS4] && !keyboardFront && !keyboardBack);
    return (hall[kHallN3] || hall[kHallN4]) && !misplaced;
}

}  // namespace pianopen
