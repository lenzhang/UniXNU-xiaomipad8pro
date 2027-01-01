/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026-2027 Leo Zhang. */
/* Which pens the touch driver takes, and in what they differ: the one place, for the driver (PianoTouch.cpp) and for the programs that say
 * whether it will take a pen (tooling/native/piano-pen-pair, piano-pen). Plain C, no allocation.
 *
 * A pen is taken by its HID report map, not by a list of products: vendor 0x0022 (Xiaomi's on every pen seen), a force in report 5 and a button usage in report 2. What
 * the map does not tell is in the table: both known pens declare the same force range and the same button range, and use them differently.
 * From piano's Ubuntu (xiaomipad-8pro-mainline a43f79c27444, device/piano-thp/src/nvt_stylus_core.cpp, input.cpp) and, for the Pro's usages,
 * Allenwdk/NativeFocusPenPro 30cd94fb4357 (BSD-2-Clause-Patent; facts only). Xiaomi's driver names three models: 1 M80P, 2 N83P, 3 P81C
 * (MiCode vendor_xiaomi_proprietary_touch-driver 6957f6b646d1, p81/nt36532/nt36xxx.h). */
#ifndef PIANO_PEN_KIND_H
#define PIANO_PEN_KIND_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { kPenVendor = 0x0022, kPenProductM80p = 0x4d80, kPenProductP81c = 0x5081 };
enum { kPenForceReport = 5, kPenButtonReport = 2 };
enum { kPenKinds = 3 };

typedef struct {
  const char *name;
  uint8_t model;        /* what the controller is told to scan for (Nt36532.h setPenScan) */
  int32_t forceMost;    /* report 5's first 16 bits, pressed hardest */
  uint8_t lower[2], upper[2];   /* report 2's usages of the two side buttons, or what stands for them; 0: none */
  bool radio;           /* wants a setup over Bluetooth at each connection (tooling/native/piano-pen-pair/PenKeep.h) */
} PenKind;

/* By model - 1. The Pro has no buttons: its squeeze (0x6e while held) is the lower one, its double tap (0x58) the upper. The M80p's 0x6e is a
 * third key that does nothing here. A product nobody has shown us is the third model, the only one left, with either pen's buttons. */
static inline const PenKind *penKindAt(unsigned index) {
  static const PenKind kinds[kPenKinds] = {
    {"Focus Pen (M80p)", 1, 8191, {0x4e, 0}, {0x4b, 0}, false},
    {"a pen we do not know", 2, 16383, {0x4e, 0x6e}, {0x4b, 0x58}, false},
    {"Focus Pen Pro (P81c)", 3, 16383, {0x6e, 0}, {0x58, 0}, true},
  };
  return &kinds[index < kPenKinds ? index : 1];
}
static inline unsigned penKindIndex(uint32_t product) {
  return product == kPenProductM80p ? 0 : product == kPenProductP81c ? 2 : 1;
}

/* Whether the report map MAP has what the driver reads: report 5 begins with one unsigned 16-bit value of a range only a force has, report 2
 * with one byte. A keyboard or a mouse of the same vendor has no such report 5. */
static inline bool penMapTaken(const uint8_t *map, size_t bytes) {
  int32_t least = 0, most = 0;
  uint32_t size = 0, count = 0, id = 0;
  bool seenForce = false, seenButton = false, force = false, button = false;
  for (size_t at = 0; map && at < bytes;) {
    const uint8_t head = map[at++];
    if (head == 0xfe) {   /* a long item: its length, its tag, its data */
      if (bytes - at < 2) return false;
      const size_t skip = (size_t)map[at] + 2;
      if (bytes - at < skip) return false;
      at += skip;
      continue;
    }
    const unsigned length = (head & 3) == 3 ? 4 : head & 3;
    if (bytes - at < length) return false;
    uint32_t value = 0;
    for (unsigned i = 0; i < length; ++i) value |= (uint32_t)map[at + i] << (8 * i);
    at += length;
    const int32_t number = length == 1 ? (int8_t)value : length == 2 ? (int16_t)value : (int32_t)value;
    switch (head & 0xfc) {
    case 0x14: least = number; break;    /* logical minimum */
    case 0x24: most = number; break;     /* logical maximum */
    case 0x74: size = value; break;      /* report size */
    case 0x94: count = value; break;     /* report count */
    case 0x84: id = value; break;        /* report ID */
    case 0x80:                           /* input */
      if (!count || !size) break;
      if (id == kPenForceReport && !seenForce) {
        seenForce = true;
        force = size == 16 && least == 0 && most >= 4095;
      }
      if (id == kPenButtonReport && !seenButton) {
        seenButton = true;
        button = size == 8;
      }
      break;
    }
  }
  return force && button;
}

/* The whole question: whether the driver takes the HID device. A pen we know needs no proof. */
static inline bool penAccepted(uint32_t vendor, uint32_t product, const uint8_t *map, size_t bytes) {
  return vendor == kPenVendor && (penKindIndex(product) != 1 || penMapTaken(map, bytes));
}

#endif
