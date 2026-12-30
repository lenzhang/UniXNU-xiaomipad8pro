// SPDX-License-Identifier: BSD-2-Clause-Patent
// What the keys say and can type on a keyboard layout: read from the layout, nothing is written.
#pragma once
#import <Carbon/Carbon.h>
#import <Foundation/Foundation.h>
#include "TouchHands.h"

// The accented forms of a letter, in the order in which an iPad set to English shows them.
static const struct {
    const char *letter, *forms;
} kTouchForms[] = {
    {"a", "àáâäæãåā"}, {"c", "çćč"}, {"e", "èéêëēėę"}, {"i", "îïíīįì"}, {"l", "ł"},  {"n", "ñń"},
    {"o", "ôöòóœøōõ"}, {"s", "ßśš"}, {"u", "ûüùúū"},   {"y", "ÿ"},      {"z", "žźż"},
};

// iPadOS-style downward key flicks on the three letter rows: Q..P -> 1..0, A..L and Z..M -> common symbols.
static const struct {
    uint8_t usage;
    const char *text;
} kTouchFlicks[] = {
    {0x14, "1"}, {0x1a, "2"}, {0x08, "3"}, {0x15, "4"}, {0x17, "5"},
    {0x1c, "6"}, {0x18, "7"}, {0x0c, "8"}, {0x12, "9"}, {0x13, "0"},
    {0x04, "@"}, {0x16, "#"}, {0x07, "$"}, {0x09, "&"}, {0x0a, "*"},
    {0x0b, "("}, {0x0d, ")"}, {0x0e, "'"}, {0x0f, "\""},
    {0x1d, "%"}, {0x1b, "-"}, {0x06, "+"}, {0x19, "="}, {0x05, "/"},
    {0x11, ";"}, {0x10, ":"},
};

static inline NSString *touchFlickText(unsigned key) {
    if (key >= kTouchKeyCount) return @"";
    const uint8_t usage = kTouchKeys[key].usage;
    for (size_t i = 0; i < sizeof(kTouchFlicks) / sizeof(*kTouchFlicks); ++i)
        if (kTouchFlicks[i].usage == usage) return @(kTouchFlicks[i].text);
    return @"";
}

// The text of a key with these modifiers of HIToolbox. DEAD: the state of a dead key before it, and after; NULL: a dead key says its
// own accent.
static inline NSString *touchText(NSData *layout, unsigned key, UInt32 modifiers, UInt32 *dead) {
    UniChar text[4];
    UniCharCount length = 0;
    UInt32 none = 0;
    if (!layout || kTouchKeys[key].mac == kTouchNoCode) return @"";
    UCKeyTranslate(layout.bytes, kTouchKeys[key].mac, kUCKeyActionDown, modifiers >> 8, LMGetKbdType(),
                   dead ? 0 : kUCKeyTranslateNoDeadKeysMask, dead ?: &none, 4, &length, text);
    return [NSString stringWithCharacters:text length:length];
}

static inline NSData *touchCurrentLayout(void) {
    TISInputSourceRef source = TISCopyCurrentKeyboardLayoutInputSource();
    NSData *layout = [(__bridge NSData *)TISGetInputSourceProperty(source, kTISPropertyUnicodeKeyLayoutData) copy];
    CFRelease(source);
    return layout;
}

static inline NSArray<NSString *> *touchLegends(NSData *layout, UInt32 modifiers) {
    NSMutableArray *legends = [NSMutableArray new];
    for (unsigned key = 0; key < kTouchKeyCount; ++key)
        [legends addObject:kTouchKeys[key].name ? @(kTouchKeys[key].name) : touchText(layout, key, modifiers, NULL)];
    return legends;
}

// Above the digits and signs, what shift makes of them; a letter and its capital are one legend.
static inline NSArray<NSString *> *touchUpperLegends(NSData *layout, UInt32 modifiers) {
    NSMutableArray *upper = [NSMutableArray new];
    for (unsigned key = 0; key < kTouchKeyCount; ++key) {
        NSString *plain = touchText(layout, key, 0, NULL), *shifted = touchText(layout, key, shiftKey, NULL);
        [upper addObject:modifiers || [plain.uppercaseString isEqual:shifted] ? @"" : shifted];
    }
    return upper;
}

// Every text the layout types with one key, or with a dead key and one after it, and the TouchStrokes that do.
static inline NSDictionary<NSString *, NSData *> *touchStrokes(NSData *layout, BOOL capsLock) {
    static const struct { UInt32 mac; uint8_t hid; } kWith[] = {{0, 0}, {shiftKey, 0x02}, {optionKey, 0x04}, {shiftKey | optionKey, 0x06}};
    NSMutableDictionary *one = [NSMutableDictionary new], *two = [NSMutableDictionary new];
    const UInt32 caps = capsLock ? alphaLock : 0;
    for (unsigned w = 0; w < 4; ++w)
        for (unsigned key = 0; key < kTouchKeyCount; ++key) {
            UInt32 dead = 0;
            TouchStroke strokes[2] = {{kTouchKeys[key].usage, kWith[w].hid}};
            NSString *text = touchText(layout, key, kWith[w].mac | caps, &dead);
            if (text.length && !one[text]) one[text] = [NSData dataWithBytes:strokes length:sizeof(*strokes)];
            if (text.length || !dead) continue;
            for (unsigned v = 0; v < 2; ++v)
                for (unsigned next = 0; next < kTouchKeyCount; ++next) {
                    UInt32 state = dead;
                    text = touchText(layout, next, kWith[v].mac | caps, &state);
                    strokes[1] = (TouchStroke){kTouchKeys[next].usage, kWith[v].hid};
                    if (text.length && !two[text]) two[text] = [NSData dataWithBytes:strokes length:sizeof(strokes)];
                }
        }
    [two addEntriesFromDictionary:one];
    return two;
}

// The letter and those of its forms the layout can type.
static inline NSArray<NSString *> *touchForms(NSString *letter, NSDictionary<NSString *, NSData *> *strokes) {
    NSMutableArray *forms = [NSMutableArray arrayWithObject:letter];
    const BOOL capital = ![letter isEqual:letter.lowercaseString];
    for (size_t i = 0; i < sizeof(kTouchForms) / sizeof(*kTouchForms); ++i) {
        if (![letter.lowercaseString isEqual:@(kTouchForms[i].letter)]) continue;
        NSString *all = @(kTouchForms[i].forms);
        for (NSUInteger c = 0; c < all.length; ++c) {
            NSString *form = [all substringWithRange:NSMakeRange(c, 1)];
            if (capital) form = form.uppercaseString;
            if (strokes[form]) [forms addObject:form];
        }
    }
    return forms;
}

// Subtle top-corner downward-flick legends on letter keys whose flick character the active layout can type.
static inline NSArray<NSString *> *touchFlickLegends(NSData *layout,
                                                     UInt32 modifiers,
                                                     NSDictionary<NSString *, NSData *> *strokes) {
    NSMutableArray *flicks = [NSMutableArray new];
    for (unsigned key = 0; key < kTouchKeyCount; ++key) {
        if (modifiers || kTouchKeys[key].mac == kTouchNoCode) {
            [flicks addObject:@""];
            continue;
        }
        NSString *plain = touchText(layout, key, 0, NULL), *shifted = touchText(layout, key, shiftKey, NULL);
        if (![plain.uppercaseString isEqual:shifted]) {
            [flicks addObject:@""];
            continue;
        }
        NSString *flick = touchFlickText(key);
        [flicks addObject:(flick.length && (!strokes || strokes[flick])) ? flick : @""];
    }
    return flicks;
}
