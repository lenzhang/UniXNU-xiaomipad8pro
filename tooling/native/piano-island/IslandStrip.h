// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Where macOS's own Dynamic Island is (docs/island.md), for what of ours is at the top of the screen: Piano Monitor's menu bar item, the
// face unlock hint of the unlock page, the on-screen keyboard at the top and its touch assistant's full-screen pull. Plain C.
//
// macOS draws the island from a picture of the screen's outline that is as wide as the screen, so its size in points goes with the
// screen's long side. Measured on the tablet at 1600 x 1068 points: 61 x 33 points at rest, 8.8 to 42.4 points below the top edge;
// 147 points wide with something playing; a strip of 45 points at the top of a full-screen app.
#ifndef PIANO_ISLAND_STRIP_H
#define PIANO_ISLAND_STRIP_H

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <math.h>
#include <stdbool.h>

// Whether macOS has its island in this boot: the device tree's word, the one MobileGestalt asks for (package/include/PianoIsland.h).
#ifdef PIANO_ISLAND_HOST_TEST
extern bool piano_island_host_shown;   // a test says it, whatever Mac it runs on
static inline bool piano_island_shown(void) { return piano_island_host_shown; }
#else
static inline bool piano_island_shown(void)
{
  const io_registry_entry_t node = IORegistryEntryFromPath(kIOMainPortDefault, "IODeviceTree:/product");
  if (!node) return false;
  CFTypeRef word = IORegistryEntryCreateCFProperty(node, CFSTR("partially-occluded-display"), kCFAllocatorDefault, 0);
  IOObjectRelease(node);
  if (word) CFRelease(word);
  return word != NULL;
}
#endif

static inline double piano_island_scaled(double points, double width, double height) { return ceil(points * fmax(width, height) / 1600.0); }

// The height of the strip at the top edge that is the island's, on the built-in screen of WIDTH x HEIGHT points.
static inline double piano_island_strip(double width, double height) { return piano_island_scaled(45.0, width, height); }

// How far below the top edge of the built-in screen something of ours in the middle starts: as before without the island, and with it
// GAP below its strip when that is more.
static inline double piano_island_below(double as_before, double gap, double width, double height)
{
  return piano_island_shown() ? fmax(as_before, piano_island_strip(width, height) + gap) : as_before;
}

// The room for our menu bar item between the island, as wide as it gets with something playing, and macOS's own items on the right.
// ITEM_RIGHT: the item's right edge, from the screen's left one, or 0 while it is not known. Our item's width does not move that edge.
static inline double piano_island_bar_room(double width, double height, double item_right)
{
  const double start = width / 2.0 + piano_island_scaled(73.5, width, height) + 16.0;
  // Battery, Wi-Fi, control centre and clock take 300 points at the least; 420 were measured in Chinese, and an English clock is longer.
  const double right = item_right > start && item_right <= width ? fmin(item_right, width - 300.0) : width - 450.0;
  return fmax(0.0, right - start);
}

#endif
