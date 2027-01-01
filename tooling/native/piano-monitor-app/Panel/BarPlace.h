// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// How wide our menu bar item may be beside macOS's Dynamic Island (W-460, W-583). macOS puts an item that does not fit behind "«" as a whole, and shows it again by
// itself as soon as it fits (measured on macOS 27.2).
#ifndef PIANO_BAR_PLACE_H
#define PIANO_BAR_PLACE_H

#include "../../piano-island/IslandStrip.h"
#include <stdbool.h>

// macOS makes the item's window this much wider than the length we ask for (measured: 276 for 260 on 27.2, 334 for 318 on 27.3).
static const double kPianoBarPadding = 16.0;

// What was seen on one size of the built-in screen, in points from its left edge; 0: not known.
typedef struct {
  double width, height;
  double right;     // the item's right edge. Our own width does not move it, other items do
  double refused;   // the narrowest window macOS put away since the item was shown last
  double edge;      // macOS has no room for an item that starts left of this
} PianoBarPlace;

// After a lock or sleep the island may be another one: what was refused may be tried once more.
static inline void piano_bar_forget(PianoBarPlace *place) { place->refused = place->edge = 0; }

// The greatest length for the item. ITEM_RIGHT: its right edge where it is shown now, else 0. PUT_AWAY: the width of its window while
// macOS keeps it behind "«" for lack of room, else 0.
//
// Why this cannot swing between two widths: while the item is away every look makes it narrower, until it is shown or is the gauge alone.
// Then its right edge is known, and EDGE, the place where the refused width would have started, only ever moves to the right: that place
// is not tried again. It gets wider only when other items make room (RIGHT), on a screen of another size, or after piano_bar_forget.
static inline double piano_bar_room(PianoBarPlace *place, double width, double height, double item_right, double put_away)
{
  if (place->width != width || place->height != height) *place = (PianoBarPlace){ .width = width, .height = height };
  // The island as wide as it gets with something playing, and a margin.
  const double start = width / 2.0 + piano_island_scaled(73.5, width, height) + 16.0;
  const bool seen = item_right > start && item_right <= width;
  if (seen) place->right = item_right;
  // Battery, Wi-Fi, control centre and clock take 300 points at the least; 420 were measured in Chinese, and an English clock is longer.
  const double right = place->right > 0 ? fmin(place->right, width - 300.0) : width - 450.0;
  if (put_away > 0) {
    place->refused = place->refused > 0 ? fmin(place->refused, put_away) : put_away;
  } else if (seen && place->refused > 0) {
    place->edge = fmax(place->edge, right - place->refused + 1.0);
    place->refused = 0;
  }
  double room = right - fmax(start, place->edge);
  if (place->refused > 0) room = fmin(room, place->refused - 1.0);
  return fmax(0.0, room - kPianoBarPadding);
}

#endif
