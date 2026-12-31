// SPDX-License-Identifier: BSD-2-Clause-Patent
// What is new: the cut of a release text, when it is read again, the way from the question before an upgrade to the list and back, and the
// list's window. Nothing comes to the screen, no network is asked and no setting is written.
// whats_new NOTES [DIR | -cut FILE...]   NOTES: docs/release-notes; DIR: write pictures of the list there instead; -cut: print what is left of
// these release texts. It runs from the app's bundle, for its texts.
#import "PianoPanel.h"
#import "StatusFormat.h"
#import <objc/runtime.h>

#define CHECK(ok, ...) do { if (!(ok)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, [NSString stringWithFormat:__VA_ARGS__].UTF8String); exit(1); } } while (0)

@interface ErhaiUpdateController (Private)
- (void)handleReleasesJSON:(NSArray *)json fromMirror:(BOOL)fromMirror;
- (void)fetchFallbackViaMirrors;
@end
@interface ErhaiStatusApp : NSObject
- (void)askToUpgrade;
- (void)showChangelog;
@end

// MARK: What would reach this Mac

static unsigned reads, shown;
static NSModalResponse (^answer)(NSAlert *);

static void replace(Class c, SEL name, id block) {
    Method m = class_getInstanceMethod(c, name);
    CHECK(m, @"%@ is gone", NSStringFromSelector(name));
    class_replaceMethod(c, name, imp_implementationWithBlock(block), method_getTypeEncoding(m));
}
static void keepOff(void) {
    replace(NSAlert.class, @selector(runModal), ^NSModalResponse(NSAlert *alert) { [alert layout]; return answer(alert); });
    replace(NSWindow.class, @selector(makeKeyAndOrderFront:), ^(NSWindow *w, id sender) { (void)w; (void)sender; });
    replace(NSWindow.class, @selector(orderFrontRegardless), ^(NSWindow *w) { (void)w; shown++; });
    replace(NSApplication.class, @selector(activateIgnoringOtherApps:), ^(NSApplication *app, BOOL on) { (void)app; (void)on; });
    replace(NSUserDefaults.class, @selector(setDouble:forKey:), ^(NSUserDefaults *d, double v, NSString *key) { (void)d; (void)v; (void)key; });
    replace(ErhaiUpdateController.class, NSSelectorFromString(@"fetch"), ^(ErhaiUpdateController *u) { (void)u; reads++; });
}

// MARK: Release texts

static NSString *notes;
static NSString *note(NSString *version) {
    NSString *path = [notes stringByAppendingPathComponent:[NSString stringWithFormat:@"v%@.md", version]];
    NSString *text = [NSString stringWithContentsOfFile:path encoding:NSUTF8StringEncoding error:nil];
    CHECK(text.length, @"%@ cannot be read", path);
    return text;
}
static NSString *changes(NSString *version) {   // of docs/release-notes: what follows its one warning
    NSString *text = note(version);
    NSUInteger at = NSMaxRange([text rangeOfString:@"\n> " options:NSBackwardsSearch]);
    at = NSMaxRange([text rangeOfString:@"\n\n" options:0 range:NSMakeRange(at, text.length - at)]);
    return [[text substringFromIndex:at] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
}
static NSString *const kDownloads = @"\n\n### 📦 一键离线刷机/升级整包\n\n| 电脑系统 | 下载 | SHA-256 |\n| --- | --- | --- |\n| **Linux** | [x.zip](https://example.org/x.zip) | `6e7c` |\n\n---\n\n";
static NSString *const kWarnings = @"> [!CAUTION]\n> **免责声明**\n> - 仅供参考\n\n> [!WARNING]\n> **请先备份。**\n\n---\n\n";
static NSString *const kHowTo = @"\n\n---\n\n## 怎样升级\n\n| 当前状态 | 做法 |\n| --- | --- |\n| `v1.2.1` | 菜单栏 |\n\n英文说明见别处。\n";
static NSString *github(NSString *headline, NSString *text) {
    return [NSString stringWithFormat:@"**%@**%@%@%@%@", headline, kDownloads, kWarnings, text, kHowTo];
}
static NSDictionary *release(NSString *version, NSString *body) {
    return @{@"tag_name": [@"v" stringByAppendingString:version], @"name": @"UniXNU", @"draft": @NO, @"body": body,
             @"html_url": @"https://example.org/release"};
}

static void cut(void) {
    NSString *headline = nil, *text = changes(@"1.3.4"), *full = github(@"拖动窗口跑满 120 Hz · `PIN` 一笔划过", text);
    NSString *bare = [@"**拖动窗口跑满 120 Hz · `PIN` 一笔划过**\n\n" stringByAppendingString:text];
    CHECK([text hasPrefix:@"这一版主要改进"] && [text hasSuffix:@"下一版继续改进。"], @"the test's own text: %@", text);
    CHECK([ErhaiReleaseChanges(full, &headline) isEqualToString:bare], @"%@", ErhaiReleaseChanges(full, nil));
    CHECK([headline isEqualToString:@"拖动窗口跑满 120 Hz · PIN 一笔划过"], @"headline: %@", headline);
    CHECK([ErhaiReleaseChanges([full stringByReplacingOccurrencesOfString:@"\n" withString:@"\r\n"], nil) isEqualToString:bare], @"with CR LF");
    // A rule between two groups of changes stays inside the changes.
    NSString *two = ErhaiReleaseChanges(github(@"a", @"## 修复\n\n- one\n\n---\n\n## 已知问题\n\n- two"), nil);
    CHECK([two isEqualToString:@"**a**\n\n## 修复\n\n- one\n\n## 已知问题\n\n- two"], @"%@", two);
    // The mirrors' text, in both languages.
    CHECK([ErhaiReleaseChanges(note(@"1.3.4"), &headline) isEqualToString:text] && !headline, @"mirror: %@", ErhaiReleaseChanges(note(@"1.3.4"), nil));
    CHECK([ErhaiReleaseChanges(note(@"1.3.5.en"), nil) hasPrefix:@"This release mainly fixes"], @"mirror, English");
    // No frame, or a part of it that is not what it should be: whole.
    for (NSString *whole in @[@"v0.2.2 是补丁版。\n\n## 新增\n\n- a", @"**Headline**\n\n## Fixed\n\n- a\n\n---\n\n## Known issues\n\n- b", @"one line",
                              [full stringByReplacingOccurrencesOfString:@"## 怎样升级" withString:@"## 已知问题"],
                              [full stringByReplacingOccurrencesOfString:@"> [!WARNING]" withString:@"还有一个改动"],
                              [full stringByReplacingOccurrencesOfString:@"SHA-256" withString:@"x"], [full substringFromIndex:2]]) {
        NSString *trimmed = [whole stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
        CHECK([ErhaiReleaseChanges(whole, &headline) isEqualToString:trimmed], @"not whole: %@", ErhaiReleaseChanges(whole, nil));
        CHECK([whole hasPrefix:@"**"] == (headline != nil), @"headline %@ of %@", headline, whole);
    }
    CHECK(!ErhaiReleaseChanges(@"", &headline).length && !headline, @"empty");
    puts("PASS release text: GitHub's frame, the mirrors' frame, no frame, a broken frame");
}

// MARK: The list

static ErhaiUpdateController *updater(void) {
    return [[ErhaiUpdateController alloc] initWithRepository:@"a/b" currentVersion:@"1.3.3" title:@"UniXNU-piano"];
}
static NSArray *threeReleases(void) {
    return @[release(@"1.3.4", github(@"拖动窗口跑满 120 Hz · 刷新率可切换到 144 Hz · 新的 Piano Monitor 界面 · PIN 一笔划过解锁", changes(@"1.3.4"))),
             release(@"1.3.5", github(@"用电脑更新时平板不再卡住 · 缩放桌面和原生分辨率一样流畅", changes(@"1.3.5"))),
             release(@"1.3.3", github(@"旧", changes(@"1.3.3")))];
}
static NSWindow *window(ErhaiUpdateController *u) { return [u valueForKey:@"window"]; }
static NSTextView *textView(ErhaiUpdateController *u) { return [u valueForKey:@"textView"]; }
static NSButton *button(NSView *root, NSString *name) {
    for (NSView *view in root.subviews) {
        if ([view isKindOfClass:NSButton.class] && [view.accessibilityIdentifier isEqualToString:name]) return (NSButton *)view;
        NSButton *found = button(view, name);
        if (found) return found;
    }
    return nil;
}

static void list(void) {
    ErhaiUpdateController *u = updater();
    __block unsigned news = 0, asked = 0;
    u.onStateChange = ^{ news++; };
    void (^open)(BOOL) = ^(BOOL offered) { [u showChangelogWithUpgrade:^{ asked++; } offered:offered]; };

    // The first opening asks; the next ones only when the answer is old, and the offered version stays offered meanwhile.
    reads = 0;
    open(NO);
    CHECK(reads == 1 && u.state == ErhaiUpdateStateChecking && [textView(u).string containsString:L(@"changelog.loading")], @"%u %@", reads, textView(u).string);
    [u handleReleasesJSON:threeReleases() fromMirror:NO];
    CHECK(u.state == ErhaiUpdateStateAvailable && [u.latestAvailableVersion isEqualToString:@"1.3.5"] && [u.latestHeadline hasPrefix:@"用电脑更新时"], @"%@", u.latestHeadline);
    NSString *text = textView(u).string;
    NSUInteger five = [text rangeOfString:@"v1.3.5\n用电脑更新时平板不再卡住"].location, four = [text rangeOfString:@"\nv1.3.4\n拖动窗口跑满"].location;
    CHECK(five == 0 && four != NSNotFound && ![text containsString:@"v1.3.3\n"], @"newest first, the installed one not: %@", text);
    for (NSString *gone in @[@"SHA-256", @"免责声明", @"怎样升级", @"**"]) CHECK(![text containsString:gone], @"%@ in %@", gone, text);
    open(NO);
    CHECK(reads == 1, @"read again at once");
    [u setValue:@([[u valueForKey:@"fetchedAt"] doubleValue] - 601.0) forKey:@"fetchedAt"];
    news = 0;
    open(NO);
    CHECK(reads == 2 && u.state == ErhaiUpdateStateAvailable && news == 0, @"an old text is read again, silently: %u %ld %u", reads, (long)u.state, news);
    [u fetchFallbackViaMirrors];   // GitHub does not answer now
    CHECK(u.state == ErhaiUpdateStateAvailable && [textView(u).string isEqualToString:text], @"no answer changes nothing");
    NSMutableArray *corrected = [threeReleases() mutableCopy];
    corrected[1] = release(@"1.3.5", github(@"改过的标题", @"- 改过"));
    [u handleReleasesJSON:corrected fromMirror:NO];
    CHECK([textView(u).string hasPrefix:@"v1.3.5\n改过的标题"] && [u.latestHeadline isEqualToString:@"改过的标题"] && news == 1, @"a corrected text shows");

    // The window: over other apps and full screen ones also while the app is not active, and nothing in it takes the finger from the scroll view.
    NSWindow *w = window(u);
    NSWindowCollectionBehavior over = NSWindowCollectionBehaviorMoveToActiveSpace | NSWindowCollectionBehaviorFullScreenAuxiliary;
    CHECK(shown == 3 && !w.hidesOnDeactivate && (w.collectionBehavior & over) == over && w.canBecomeKeyWindow, @"%u, hides %d", shown, w.hidesOnDeactivate);
    CHECK(!textView(u).selectable && textView(u).enclosingScrollView.hasVerticalScroller, @"the text takes the finger");
    [textView(u).textStorage enumerateAttribute:NSLinkAttributeName inRange:NSMakeRange(0, textView(u).textStorage.length) options:0
                                     usingBlock:^(id link, NSRange r, BOOL *stop) { (void)r; (void)stop; CHECK(!link, @"a dead link"); }];
    for (NSValue *size in @[[NSValue valueWithSize:NSMakeSize(760, 640)], [NSValue valueWithSize:NSMakeSize(420, 320)]]) {
        [w setFrame:(NSRect){NSZeroPoint, size.sizeValue} display:NO];
        [w layoutIfNeeded];
        for (NSString *name in @[@"changelog.upgrade", @"changelog.releases", @"changelog.close"]) {
            NSButton *b = button(w.contentView, name);
            NSRect f = [b convertRect:b.bounds toView:nil];
            CHECK(!b.hiddenOrHasHiddenAncestor && NSWidth(f) >= 44 && NSHeight(f) == 44 && NSContainsRect(w.contentView.bounds, f), @"%@ at %@", name, NSStringFromRect(f));
        }
    }
    [button(w.contentView, @"changelog.upgrade") performClick:nil];
    CHECK(asked == 1, @"the button leads to the question");

    // Nothing newer: the installed version's text, and the button only for who comes from the question.
    u = updater();
    [u handleReleasesJSON:@[threeReleases()[2]] fromMirror:NO];
    open = ^(BOOL offered) { [u showChangelogWithUpgrade:^{ asked++; } offered:offered]; };
    open(NO);
    CHECK([textView(u).string hasPrefix:@"v1.3.3\n旧\n"] && !u.latestHeadline && button(window(u).contentView, @"changelog.upgrade").hidden, @"%@", textView(u).string);
    open(YES);
    CHECK(!button(window(u).contentView, @"changelog.upgrade").hidden, @"the way back to the question");
    puts("PASS list: newest first with its number, changes only, read again after 10 minutes, buttons, window");
}

// MARK: The question and back

@interface Services : NSObject
@property (nonatomic) BOOL updateOffered, defaultKeep, present;
@property (nonatomic, strong) NSNumber *staged;
@end
@implementation Services
- (NSString *)checkMaintUpgradeReadyWithBatteryPercent:(int)p hasBattery:(BOOL)b onAC:(BOOL)ac { (void)p; (void)b; (void)ac; return nil; }
- (BOOL)inspectSharedVolumeWithOutGib:(int *)gib outDefaultKeep:(BOOL *)keep { *gib = 64; *keep = self.defaultKeep; return self.present; }
- (void)stageMaintUpgradeForVersion:(NSString *)v keepShared:(NSNumber *)keep completion:(id)done { (void)v; (void)done; self.staged = keep ?: @(-1); }
@end

static void question(void) {
    ErhaiStatusApp *app = [ErhaiStatusApp new];
    Services *services = [Services new];
    services.present = services.defaultKeep = YES;
    ErhaiUpdateController *u = updater();
    [u handleReleasesJSON:threeReleases() fromMirror:NO];
    [app setValue:services forKey:@"services"];
    [app setValue:u forKey:@"platformUpdater"];
    __block unsigned questions = 0;
    __block NSControlStateValue box = -1;
    __block NSModalResponse next = NSAlertSecondButtonReturn;
    __block BOOL untick = NO;
    answer = ^NSModalResponse(NSAlert *alert) {
        questions++;
        CHECK(alert.buttons.count == 3 && [alert.buttons[2].title isEqualToString:L(@"upgrade.newsButton")] &&
              [alert.buttons[2].accessibilityIdentifier isEqualToString:@"upgrade.news"], @"%@", [alert.buttons valueForKey:@"title"]);
        for (NSButton *b in alert.buttons) CHECK(NSHeight(b.frame) >= 44, @"%@ is %g high", b.title, NSHeight(b.frame));
        NSButton *keep = (NSButton *)alert.accessoryView;
        box = keep ? keep.state : -1;
        CHECK(!keep || NSHeight(keep.frame) >= 44, @"the checkbox is %g high", NSHeight(keep.frame));
        if (untick) keep.state = NSControlStateValueOff;
        return next;
    };
    shown = 0;
    [app askToUpgrade];
    CHECK(questions == 1 && box == NSControlStateValueOn && !shown && !services.staged, @"cancel");
    // Unticked, then to the list and back: still unticked, and what is staged says so.
    next = NSAlertThirdButtonReturn; untick = YES;
    [app askToUpgrade];
    CHECK(questions == 2 && shown == 1 && !services.staged, @"the list opens once and nothing starts: %u %u", questions, shown);
    next = NSAlertFirstButtonReturn; untick = NO;
    [button(window(u).contentView, @"changelog.upgrade") performClick:nil];
    CHECK(questions == 3 && box == NSControlStateValueOff && [services.staged isEqual:@NO], @"the choice is kept: %ld, staged %@", (long)box, services.staged);
    // Unticked, to the list, and closed there: the next question starts from the default again, from the page or from the list.
    services.staged = nil;
    next = NSAlertThirdButtonReturn; untick = YES;
    [app askToUpgrade];
    [button(window(u).contentView, @"changelog.close") performClick:nil];
    next = NSAlertSecondButtonReturn; untick = NO;
    [app askToUpgrade];
    CHECK(box == NSControlStateValueOn, @"a choice of a question that was left comes back");
    [app showChangelog];
    [button(window(u).contentView, @"changelog.upgrade") performClick:nil];
    CHECK(questions == 6 && box == NSControlStateValueOn && !services.staged, @"from the page's list");
    // No Shared volume: nothing is chosen, and nothing appears on the way back.
    services.present = NO; next = NSAlertThirdButtonReturn;
    [app askToUpgrade];
    next = NSAlertFirstButtonReturn;
    [button(window(u).contentView, @"changelog.upgrade") performClick:nil];
    CHECK(box == -1 && [services.staged isEqual:@(-1)], @"staged %@", services.staged);
    puts("PASS question: three buttons, to the list and back with the choice, closed and cancelled without it");
}

// MARK: Pictures

static void pictures(NSString *folder) {
    NSString *language = NSBundle.mainBundle.preferredLocalizations.firstObject;
    language = [language hasPrefix:@"zh"] ? @"zh" : @"en";
    void (^save)(ErhaiUpdateController *, NSString *, NSSize, BOOL, CGFloat) = ^(ErhaiUpdateController *u, NSString *name, NSSize size, BOOL dark, CGFloat down) {
        NSWindow *w = window(u);
        w.appearance = [NSAppearance appearanceNamed:dark ? NSAppearanceNameDarkAqua : NSAppearanceNameAqua];
        [w setFrame:(NSRect){NSMakePoint(-9000, -9000), size} display:NO];
        [w layoutIfNeeded];
        [textView(u) scrollPoint:NSMakePoint(0, down)];
        [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.2]];
        NSView *view = w.contentView.superview;   // with the window's own buttons
        NSBitmapImageRep *rep = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:NULL pixelsWide:(NSInteger)size.width * 2 pixelsHigh:(NSInteger)size.height * 2
            bitsPerSample:8 samplesPerPixel:4 hasAlpha:YES isPlanar:NO colorSpaceName:NSDeviceRGBColorSpace bytesPerRow:0 bitsPerPixel:0];
        rep.size = size;
        [view cacheDisplayInRect:view.bounds toBitmapImageRep:rep];
        NSString *path = [folder stringByAppendingPathComponent:[NSString stringWithFormat:@"%@-%@.png", name, language]];
        CHECK([[rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}] writeToFile:path atomically:YES], @"%@", path);
        printf("  %s-%s\n", name.UTF8String, language.UTF8String);
    };
    NSSize size = NSMakeSize(760, 640);
    ErhaiUpdateController *u = updater();
    [u handleReleasesJSON:threeReleases() fromMirror:NO];
    [u showChangelogWithUpgrade:^{} offered:NO];
    save(u, @"whats-new", size, NO, 0);
    save(u, @"whats-new-dark", size, YES, 0);
    [textView(u).layoutManager ensureLayoutForTextContainer:textView(u).textContainer];
    NSUInteger at = [textView(u).string rangeOfString:@"\nv1.3.4\n"].location + 1;
    NSRect older = [textView(u).layoutManager boundingRectForGlyphRange:NSMakeRange(at, 1) inTextContainer:textView(u).textContainer];
    save(u, @"whats-new-older", size, NO, NSMinY(older) - 260);
    save(u, @"whats-new-800x534", NSMakeSize(760, 488), NO, 0);
    u = updater();
    [u handleReleasesJSON:@[release(@"1.3.5", note([language isEqualToString:@"zh"] ? @"1.3.5" : @"1.3.5.en"))] fromMirror:YES];
    [u showChangelogWithUpgrade:^{} offered:NO];
    save(u, @"whats-new-from-mirror", size, NO, 0);
    u = updater();
    [u handleReleasesJSON:@[threeReleases()[2]] fromMirror:NO];
    [u showChangelogWithUpgrade:^{} offered:NO];
    save(u, @"whats-new-up-to-date", size, NO, 0);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyProhibited];
        CHECK(argc > 1, @"whats_new NOTES [DIR | -cut FILE...]");
        notes = @(argv[1]);
        if (argc > 3 && !strcmp(argv[2], "-cut")) {
            for (int i = 3; i < argc; ++i) {
                NSString *headline = nil, *body = [NSString stringWithContentsOfFile:@(argv[i]) encoding:NSUTF8StringEncoding error:nil];
                NSString *kept = ErhaiReleaseChanges(body, &headline);
                printf("=== %s: %lu of %lu characters; headline: %s\n%s\n", argv[i], kept.length, body.length, headline.UTF8String, kept.UTF8String);
            }
            return 0;
        }
        CHECK(![L(@"changelog.close") isEqualToString:@"changelog.close"], @"the app's texts are not there");
        keepOff();
        if (argc > 2 && argv[2][0] != '-') {   // not the language's option
            pictures(@(argv[2]));
            return 0;
        }
        cut();
        list();
        question();
    }
}
