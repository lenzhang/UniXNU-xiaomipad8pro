// SPDX-License-Identifier: BSD-2-Clause-Patent
// The accented forms on real keyboard layouts: the reports for each are typed into the layout again and have to give that form.
// Reads the layouts of this Mac; none is selected or enabled.
#import "../TouchLayout.h"
#undef assert
#define assert(e) ((e) ? (void)0 : (fprintf(stderr, "touch_layout.m:%d: %s\n", __LINE__, #e), exit(1)))

static NSData *layoutNamed(NSString *name) {
    NSArray *all = CFBridgingRelease(TISCreateInputSourceList((__bridge CFDictionaryRef)@{(__bridge id)kTISPropertyInputSourceID: name}, true));
    return all.count ? (__bridge NSData *)TISGetInputSourceProperty((__bridge TISInputSourceRef)all[0], kTISPropertyUnicodeKeyLayoutData) : nil;
}

static void type(NSMutableString *text, NSData *layout, BOOL capsLock, TouchReport *last, UInt32 *dead, TouchQueue q) {
    for (unsigned i = 0; i < q.count; ++i) {
        const TouchReport r = q.report[i];
        for (unsigned key = 0; key < kTouchKeyCount; ++key) {
            const uint8_t usage = kTouchKeys[key].usage;
            if (usage >= 88 || !(r.keys[usage / 8] >> usage % 8 & 1) || last->keys[usage / 8] >> usage % 8 & 1) continue;
            if (usage == kTouchDelete) [text deleteCharactersInRange:NSMakeRange(text.length - 1, 1)];
            else [text appendString:touchText(layout, key, (r.modifiers & 0x22 ? shiftKey : 0) | (r.modifiers & 0x44 ? optionKey : 0) |
                                                       (capsLock ? alphaLock : 0), dead)];
        }
        *last = r;
    }
}

int main(void) {
    @autoreleasepool {
        // The table: one small letter a row, each form once, one character with the letter's other case beside it.
        NSMutableSet *seen = [NSMutableSet new];
        for (size_t i = 0; i < sizeof(kTouchForms) / sizeof(*kTouchForms); ++i) {
            NSString *letter = @(kTouchForms[i].letter), *forms = @(kTouchForms[i].forms);
            assert(letter.length == 1 && [letter isEqual:letter.lowercaseString] && forms.length && forms.length < 10);
            assert([forms isEqual:forms.lowercaseString] && [forms isEqual:forms.precomposedStringWithCanonicalMapping]);
            for (NSUInteger c = 0; c <= forms.length; ++c) {
                NSString *one = c ? [forms substringWithRange:NSMakeRange(c - 1, 1)] : letter;
                assert(![seen containsObject:one]);
                [seen addObject:one];
            }
        }
        unsigned typed = 0;
        for (NSString *name in @[@"ABC", @"US", @"USExtended", @"British", @"German", @"French", @"Spanish-ISO", @"Dvorak"]) {
            NSData *layout = layoutNamed([@"com.apple.keylayout." stringByAppendingString:name]);
            if (!layout) { printf("  no layout %s here\n", name.UTF8String); continue; }
            unsigned here = 0;
            for (int with = 0; with < 4; ++with) {
                const BOOL capsLock = with & 1, shift = with & 2;
                NSDictionary *strokes = touchStrokes(layout, capsLock);
                for (unsigned key = 0; key < kTouchKeyCount; ++key) {
                    if (kTouchKeys[key].mac == kTouchNoCode) continue;
                    NSString *letter = touchText(layout, key, (shift ? shiftKey : 0) | (capsLock ? alphaLock : 0), NULL);
                    if (!letter.length) continue;
                    NSArray *forms = touchForms(letter, strokes);
                    assert([forms[0] isEqual:letter]);
                    for (unsigned form = 1; form < forms.count; ++form, ++here) {
                        TouchHands h = {0};
                        TouchReport last = {0};
                        UInt32 dead = 0;
                        NSMutableString *text = [@"x" mutableCopy];
                        NSData *how = strokes[forms[form]];
                        assert(how.length && how.length % sizeof(TouchStroke) == 0 && how.length / sizeof(TouchStroke) <= 2);
                        unsigned shiftKeyIndex = 0;
                        while (kTouchKeys[shiftKeyIndex].usage != 0xe1) ++shiftKeyIndex;
                        if (shift) {
                            type(text, layout, capsLock, &last, &dead, touch_press(&h, shiftKeyIndex, 0, 0, false));
                            type(text, layout, capsLock, &last, &dead, touch_lift(&h, shiftKeyIndex, true, NULL, 0));
                        }
                        type(text, layout, capsLock, &last, &dead, touch_press(&h, key, 0, 0, true));
                        assert(([text isEqual:[@"x" stringByAppendingString:letter]]));
                        type(text, layout, capsLock, &last, &dead, touch_held(&h, (unsigned)forms.count));
                        h.chosen = form;
                        type(text, layout, capsLock, &last, &dead, touch_lift(&h, key, false, how.bytes, (unsigned)(how.length / sizeof(TouchStroke))));
                        if (![text isEqual:[@"x" stringByAppendingString:forms[form]]])
                            fprintf(stderr, "%s: %s for %s\n", name.UTF8String, text.UTF8String, [forms[form] UTF8String]), assert(!"the form");
                        // Nothing is left of the accent: the next letter is plain.
                        type(text, layout, capsLock, &last, &dead, touch_press(&h, key, 0, 0, true));
                        type(text, layout, capsLock, &last, &dead, touch_lift(&h, key, true, NULL, 0));
                        assert(([text isEqual:[NSString stringWithFormat:@"x%@%@", forms[form], touchText(layout, key, capsLock ? alphaLock : 0, NULL)]]));
                        assert(!memcmp(&last, &(TouchReport){0}, sizeof(last)));
                        assert(forms.count <= touch_form_room(key, kTouchWhole));
                    }
                }
            }
            printf("  %s: %u forms typed\n", name.UTF8String, here);
            assert(here);
            typed += here;

            // Verify downward key flicks on every layout: Q..P -> 1..0 and symbol flicks on A..L / Z..M.
            NSDictionary *plainStrokes = touchStrokes(layout, NO);
            NSArray<NSString *> *flicks = touchFlickLegends(layout, 0, plainStrokes);
            NSArray<NSString *> *shiftedFlicks = touchFlickLegends(layout, shiftKey, plainStrokes);
            assert(flicks.count == kTouchKeyCount && shiftedFlicks.count == kTouchKeyCount);
            unsigned flickCount = 0;
            for (unsigned key = 0; key < kTouchKeyCount; ++key) {
                assert([shiftedFlicks[key] isEqual:@""]);
                NSString *want = flicks[key];
                if (!want.length) continue;
                ++flickCount;
                NSData *how = plainStrokes[want];
                assert(how.length && how.length % sizeof(TouchStroke) == 0 && how.length / sizeof(TouchStroke) <= 2);
                TouchHands h = {0};
                TouchReport last = {0};
                UInt32 dead = 0;
                NSMutableString *text = [@"x" mutableCopy];
                type(text, layout, NO, &last, &dead, touch_press(&h, key, 100, 100, true));
                touch_arm_flick(&h, true);
                type(text, layout, NO, &last, &dead, touch_move(&h, key, kTouchWhole, 100, 152, 1600, 427));
                assert(h.kind == TOUCH_FLICK);
                type(text, layout, NO, &last, &dead, touch_lift(&h, key, true, how.bytes, (unsigned)(how.length / sizeof(TouchStroke))));
                assert([text isEqual:[@"x" stringByAppendingString:want]]);
                assert(!memcmp(&last, &(TouchReport){0}, sizeof(last)) && dead == 0);
            }
            assert(flickCount >= 16);
            if ([name isEqualToString:@"ABC"] || [name isEqualToString:@"US"]) {
                const uint8_t topRow[10] = {0x14, 0x1a, 0x08, 0x15, 0x17, 0x1c, 0x18, 0x0c, 0x12, 0x13};
                NSArray<NSString *> *digits = @[@"1", @"2", @"3", @"4", @"5", @"6", @"7", @"8", @"9", @"0"];
                for (unsigned d = 0; d < 10; ++d) {
                    unsigned kIdx = 0;
                    while (kTouchKeys[kIdx].usage != topRow[d]) ++kIdx;
                    assert([flicks[kIdx] isEqual:digits[d]]);
                }
            }
        }
        printf("touch layout PASS (%u forms)\n", typed);
    }
    return 0;
}
