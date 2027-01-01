// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Where the open panel hangs. Decided once, when it opens: the menu bar item changes its width with the readings, and macOS moves it or
// puts it behind "«" as the other items come and go. A popover on the item's own button goes along, and a press lands on another control.
#ifndef PIANO_PANEL_ANCHOR_H
#define PIANO_PANEL_ANCHOR_H

#import <Foundation/Foundation.h>

// Whether ITEM, the frame of the item's window, is a place in the menu bar of SCREEN. An item behind "«" is at {0, -height}, or, when it
// is too wide, has its old left edge and ends beyond the screen (measured on macOS 27.2). With a display below the first one {0, -height}
// is that display's top left corner, where the Apple menu is and never an item.
static inline BOOL piano_panel_item_seen(NSRect item, NSRect screen)
{
    return NSWidth(item) > 0 && NSContainsRect(NSInsetRect(screen, 0, -1), item) && NSMinX(item) > NSMinX(screen);
}

// What the panel opens below: the item where it is seen, else the right end of the menu bar. MENU_BAR_BOTTOM: of SCREEN.
static inline NSRect piano_panel_anchor(NSRect item, NSRect screen, CGFloat menu_bar_bottom)
{
    if (piano_panel_item_seen(item, screen)) return item;
    return NSMakeRect(NSMaxX(screen) - 32, menu_bar_bottom, 24, NSMaxY(screen) - menu_bar_bottom + 1);
}

#endif
