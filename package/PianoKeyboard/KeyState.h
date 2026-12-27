// SPDX-License-Identifier: GPL-2.0-only
// Adapted from drivers/input/keyboard/oneplus-pogo-keyboard.c,
// linux-sm8750 658c139dd9f3f51acd019545febb65f7a7956be2. Modifier positions and
// the Fn layer come from [keyboard.layout] of the board file.
// Piano adaptation of KeyState and ErhaiKeyboard.cpp sendKeys. WN8030 report 6
// has one consumer usage. Keep the regional layout and the Right Ctrl number row.
#pragma once
#include <stdint.h>

namespace pianokeyboard {
struct KeyState {
  // The two packets describe one physical keyboard. Interpret Fn at press
  // time. A held key keeps that usage until it is released.
  uint8_t boot[8] = {}, mapped[256] = {};
  uint16_t media = 0;
  uint8_t mediaAsKey = 0;
  uint16_t mediaAsConsumer = 0;

  // HID Consumer AC Search (magnifier) and the donor's consumer Fn.
  // Do not commandeer F23 or remap the regional Alt/GUI positions.
  bool fn() const { return media == 0x221 || media == 0x1d0; }

  static uint8_t fnKeyboard(uint8_t v)
  {
    // Backspace, Left, Right, Up, Down on a Mac with Fn.
    constexpr uint8_t keys[][2] = {{0x2a,0x4c}, {0x50,0x4a}, {0x4f,0x4d}, {0x52,0x4b}, {0x51,0x4e}};
    for (const auto &e : keys) if (e[0] == v) return e[1];
    return v;
  }

  // Standard brightness, transport and volume positions from the donor
  // table. Piano selects its function row with Right Ctrl.
  bool consumer(uint16_t usage, bool fnRow)
  {
    if (media == usage) return false;
    media = usage;
    mediaAsKey = 0;
    if (fnRow && (boot[0] & 0x10)) {
      constexpr uint8_t row[][2] = {{0x70,0x3a}, {0x6f,0x3b}, {0xb6,0x40}, {0xcd,0x41},
                                    {0xb5,0x42}, {0xe2,0x43}, {0xea,0x44}, {0xe9,0x45}};
      for (const auto &e : row) if (e[0] == usage) mediaAsKey = e[1];
    }
    mediaAsConsumer = fn() || mediaAsKey ? 0 : usage;
    return true;
  }

  void keyboard(const uint8_t *d, bool rollover, bool fnRow)
  {
    uint8_t previous[8];
    for (unsigned i = 0; i < 8; ++i) {
      previous[i] = boot[i];
      if (i < 2 || !rollover) boot[i] = d[i];
    }
    if (rollover) return;
    for (unsigned i = 2; i < 8; ++i) {
      const uint8_t k = boot[i];
      bool held = false;
      for (unsigned j = 2; j < 8; ++j) held |= k == previous[j];
      if (!k || held) continue;
      const int slot = rowSlot(k);
      if (slot >= 0 && (fn() || (fnRow && (boot[0] & 0x10)))) mapped[k] = uint8_t(0x3a + slot);
      else mapped[k] = fn() ? fnKeyboard(k) : k;
    }
  }

  static int rowSlot(uint8_t usage)
  {
    if (usage >= 0x1e && usage <= 0x27) return usage - 0x1e;
    if (usage == 0x2d) return 10;
    if (usage == 0x2e) return 11;
    return -1;
  }

  uint16_t fnHeld() const
  {
    uint16_t down = 0;
    for (unsigned i = 2; i < 8; ++i) {
      const int slot = rowSlot(boot[i]);
      if (slot >= 0 && mapped[boot[i]] != boot[i]) down |= uint16_t(1u << slot);
    }
    return down;
  }

  void reports(uint8_t (&keys)[9], uint8_t (&usage)[3]) const
  {
    keys[0] = 5;
    keys[1] = (fnHeld() || mediaAsKey) ? uint8_t(boot[0] & ~0x10) : boot[0];
    keys[2] = fn();
    unsigned n = 3;
    for (unsigned i = 2; i < 8; ++i) if (boot[i]) keys[n++] = mapped[boot[i]];
    if (mediaAsKey && n < 9) {
      bool held = false;
      for (unsigned i = 3; i < n; ++i) held |= keys[i] == mediaAsKey;
      if (!held) keys[n++] = mediaAsKey;
    }
    while (n < 9) keys[n++] = 0;
    usage[0] = 6;
    usage[1] = uint8_t(mediaAsConsumer);
    usage[2] = uint8_t(mediaAsConsumer >> 8);
  }
};
}
