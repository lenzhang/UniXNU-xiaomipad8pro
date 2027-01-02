// SPDX-License-Identifier: BSD-2-Clause-Patent
// GitHub Releases update checker and Markdown release notes NSPanel.
// Uses an ephemeral NSURLSession with fixed, non-identifying headers and no cookies or disk cache.
#import "UpdateChecker.h"
#import "ErhaiVersion.h"
#import "StatusFormat.h"

static const NSTimeInterval kAutoCheckIntervalSec = 86400.0;
static const NSTimeInterval kReadAgainSec = 600.0;   // the list, opened again: a text may have been corrected

@interface ErhaiReleaseEntry : NSObject
@property (nonatomic, copy) NSString *tagName;
@property (nonatomic, copy) NSString *displayVersion;
@property (nonatomic, copy) NSString *changes;
@property (nonatomic, copy, nullable) NSString *headline;
@property (nonatomic, copy) NSString *htmlURL;
@end

static NSString *stripLeadingV(NSString *tag) {
    if (tag.length > 1 && ([tag hasPrefix:@"v"] || [tag hasPrefix:@"V"])) {
        return [tag substringFromIndex:1];
    }
    return tag;
}

static NSAttributedString *inlineMarkdown(NSString *line) {
    NSAttributedStringMarkdownParsingOptions *opts = [[NSAttributedStringMarkdownParsingOptions alloc] init];
    opts.interpretedSyntax = NSAttributedStringMarkdownInterpretedSyntaxInlineOnlyPreservingWhitespace;
    opts.failurePolicy = NSAttributedStringMarkdownParsingFailureReturnPartiallyParsedIfPossible;
    return [[NSAttributedString alloc] initWithMarkdownString:line options:opts baseURL:nil error:nil]
        ?: [[NSAttributedString alloc] initWithString:line];
}

static NSString *trimmed(NSString *text) {
    return [text stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
}

// Two frames are known. Anything else comes back whole: a cut must not lose a change.
NSString *ErhaiReleaseChanges(NSString *body, NSString **headline) {
    if (headline) *headline = nil;
    NSString *text = trimmed([body stringByReplacingOccurrencesOfString:@"\r\n" withString:@"\n"]);
    NSArray<NSString *> *lines = [text componentsSeparatedByString:@"\n"];
    NSString *first = trimmed(lines[0]);
    BOOL bold = [first hasPrefix:@"**"];
    if (bold && headline) *headline = inlineMarkdown(first).string;

    // GitHub: headline and downloads, warnings, the changes, how to update, with a rule between them.
    NSMutableArray<NSMutableArray<NSString *> *> *parts = [NSMutableArray arrayWithObject:[NSMutableArray array]];
    for (NSString *line in lines) {
        if ([trimmed(line) isEqualToString:@"---"]) [parts addObject:[NSMutableArray array]];
        else [parts.lastObject addObject:line];
    }
    NSString *(^part)(NSUInteger) = ^(NSUInteger i) { return trimmed([parts[i] componentsJoinedByString:@"\n"]); };
    if (bold && parts.count >= 4 && [part(0) containsString:@"SHA-256"]) {
        BOOL warnings = part(1).length > 0;
        for (NSString *line in parts[1]) warnings = warnings && (!trimmed(line).length || [line hasPrefix:@">"]);
        NSString *howTo = [part(parts.count - 1) componentsSeparatedByString:@"\n"][0];
        if (warnings && [howTo rangeOfString:@"^#+ .*(升级|安装|upgrade|update|install)"
                                     options:NSRegularExpressionSearch | NSCaseInsensitiveSearch].location != NSNotFound) {
            NSMutableArray<NSString *> *kept = [NSMutableArray arrayWithObject:first];
            for (NSUInteger i = 2; i + 1 < parts.count; ++i) [kept addObject:part(i)];
            return [kept componentsJoinedByString:@"\n\n"];
        }
    }

    // docs/release-notes, which the mirrors give: the languages, title, date and device, one warning, the changes.
    if ([first containsString:@"[English]("] || [first hasPrefix:@"[简体中文]("]) {
        NSUInteger i = 0;
        while (i < lines.count && ![lines[i] hasPrefix:@"> [!CAUTION]"] && ![lines[i] hasPrefix:@"## "]) ++i;
        if (i < lines.count && [lines[i] hasPrefix:@">"]) {
            while (i < lines.count && [lines[i] hasPrefix:@">"]) ++i;
            NSString *rest = trimmed([[lines subarrayWithRange:NSMakeRange(i, lines.count - i)] componentsJoinedByString:@"\n"]);
            if (rest.length) return rest;
        }
    }
    return text;
}

static NSAttributedString *renderMarkdownDocument(NSString *markdown) {
    NSMutableAttributedString *doc = [[NSMutableAttributedString alloc] init];
    for (NSString *raw in [markdown componentsSeparatedByString:@"\n"]) {
        NSString *line = [raw hasSuffix:@"\r"] ? [raw substringToIndex:raw.length - 1] : raw;
        if (!trimmed(line).length) continue;   // the paragraphs have their own distance
        NSFont *lineFont = [NSFont systemFontOfSize:15.0];
        NSString *content = line;
        CGFloat before = 0.0, after = 8.0, firstIndent = 0.0, indent = 0.0;

        if ([line hasPrefix:@"# "]) {
            lineFont = [NSFont boldSystemFontOfSize:24.0];
            content = [line substringFromIndex:2];
            before = 30.0;
        } else if ([line hasPrefix:@"## "]) {
            lineFont = [NSFont boldSystemFontOfSize:18.0];
            content = [line substringFromIndex:3];
            before = 16.0;
        } else if ([line hasPrefix:@"### "]) {
            lineFont = [NSFont boldSystemFontOfSize:16.0];
            content = [line substringFromIndex:4];
            before = 10.0;
        } else if ([line hasPrefix:@"- "] || [line hasPrefix:@"* "]) {
            content = [@"•\t" stringByAppendingString:[line substringFromIndex:2]];
            indent = 16.0;
        } else if ([line hasPrefix:@"  - "] || [line hasPrefix:@"  * "]) {
            content = [@"◦\t" stringByAppendingString:[line substringFromIndex:4]];
            firstIndent = 16.0;
            indent = 32.0;
        } else if ([line hasPrefix:@"  "]) {   // goes on with the item above
            content = trimmed(line);
            firstIndent = indent = 16.0;
        }

        NSMutableAttributedString *styled = [inlineMarkdown(content) mutableCopy];
        NSRange fullRange = NSMakeRange(0, styled.length);
        NSMutableParagraphStyle *ps = [[NSMutableParagraphStyle alloc] init];
        ps.paragraphSpacingBefore = doc.length ? before : 0.0;
        ps.paragraphSpacing = after;
        ps.firstLineHeadIndent = firstIndent;
        ps.headIndent = indent;
        ps.tabStops = @[[[NSTextTab alloc] initWithTextAlignment:NSTextAlignmentLeft location:indent options:@{}]];
        ps.lineHeightMultiple = 1.2;

        [styled removeAttribute:NSLinkAttributeName range:fullRange];   // the text takes no tap: the button leads to the page
        [styled addAttribute:NSForegroundColorAttributeName value:NSColor.labelColor range:fullRange];
        [styled addAttribute:NSParagraphStyleAttributeName value:ps range:fullRange];
        [styled enumerateAttribute:NSInlinePresentationIntentAttributeName inRange:fullRange options:0
                        usingBlock:^(NSNumber *intent, NSRange r, BOOL *stop) {
            (void)stop;
            NSInlinePresentationIntent kind = intent.unsignedIntegerValue;
            NSFont *font = lineFont;
            if (kind & NSInlinePresentationIntentCode)
                font = [NSFont monospacedSystemFontOfSize:lineFont.pointSize - 1.0
                                                   weight:kind & NSInlinePresentationIntentStronglyEmphasized ? NSFontWeightBold : NSFontWeightRegular];
            else if (kind & NSInlinePresentationIntentStronglyEmphasized)
                font = [NSFontManager.sharedFontManager convertFont:font toHaveTrait:NSBoldFontMask];
            else if (kind & NSInlinePresentationIntentEmphasized)
                font = [NSFontManager.sharedFontManager convertFont:font toHaveTrait:NSItalicFontMask];
            [styled addAttribute:NSFontAttributeName value:font range:r];
        }];
        [styled.mutableString appendString:@"\n"];
        [doc appendAttributedString:styled];
    }
    return doc;
}

@implementation ErhaiReleaseEntry
@end

NSArray<NSString *> *ErhaiUpgradeQuestion(ErhaiUpdateState state, BOOL offered, NSString *installed) {
    NSString *body = L(@"upgrade.confirmBody");
    if (offered || state == ErhaiUpdateStateAvailable || !installed.length)
        return @[L(@"upgrade.confirmTitle"), body, L(@"upgrade.confirmButton")];
    if (state == ErhaiUpdateStateUpToDate)
        return @[[NSString stringWithFormat:L(@"upgrade.againTitle"), installed],
                 [NSString stringWithFormat:L(@"upgrade.againBody"), installed], L(@"upgrade.againButton")];
    // Not checked since the app started, or no answer: what is installed may be the newest.
    return @[L(@"upgrade.confirmTitle"),
             [NSString stringWithFormat:@"%@\n\n%@", [NSString stringWithFormat:L(@"upgrade.unknownBody"), installed], body],
             L(@"upgrade.confirmButton")];
}

NSString *ErhaiUpgradeVersions(NSString *installed, NSString *target) {
    NSMutableArray<NSString *> *versions = [NSMutableArray array];
    if (installed.length && ![installed isEqualToString:target ?: @""]) [versions addObject:[@"v" stringByAppendingString:installed]];
    if (target.length) [versions addObject:[@"v" stringByAppendingString:target]];
    return [versions componentsJoinedByString:@" → "];
}

// As the buttons of the settings window (PianoPill, the round X): 44 points high for a finger.
@interface ErhaiPillButton : NSButton
@property (nonatomic) BOOL primary;
@end

@implementation ErhaiPillButton
+ (instancetype)pillWithTitle:(NSString *)title {
    ErhaiPillButton *pill = [self buttonWithTitle:title target:nil action:NULL];
    pill.bordered = NO;
    pill.focusRingType = NSFocusRingTypeNone;
    pill.font = [NSFont systemFontOfSize:15.0 weight:NSFontWeightMedium];
    return pill;
}
- (NSSize)intrinsicContentSize {
    if (self.image) return NSMakeSize(44.0, 44.0);
    return NSMakeSize(MAX(72.0, ceil([self.title sizeWithAttributes:@{NSFontAttributeName: self.font}].width) + 40.0), 44.0);
}
- (NSEdgeInsets)alignmentRectInsets {
    return NSEdgeInsetsZero;   // the shape fills the frame
}
- (void)drawRect:(NSRect)dirty {
    (void)dirty;
    NSBezierPath *shape = [NSBezierPath bezierPathWithRoundedRect:self.bounds xRadius:22.0 yRadius:22.0];
    [self.primary ? NSColor.controlAccentColor : [NSColor.labelColor colorWithAlphaComponent:0.09] setFill];
    [shape fill];
    if (self.highlighted) {
        [[NSColor.labelColor colorWithAlphaComponent:0.10] setFill];
        [shape fill];
    }
    NSSize size = self.image ? self.image.size : [self.title sizeWithAttributes:@{NSFontAttributeName: self.font}];
    NSRect inner = NSMakeRect(NSMidX(self.bounds) - size.width / 2.0, NSMidY(self.bounds) - size.height / 2.0, size.width, size.height);
    if (self.image) [self.image drawInRect:inner fromRect:NSZeroRect operation:NSCompositingOperationSourceOver fraction:1.0 respectFlipped:YES hints:nil];
    else [self.title drawInRect:inner withAttributes:@{NSFontAttributeName: self.font,
                                                       NSForegroundColorAttributeName: self.primary ? NSColor.whiteColor : NSColor.labelColor}];
}
@end

@implementation ErhaiUpdateController {
    NSString *_currentVersion;
    NSString *_title;
    NSString *_releasesURL;
    NSString *_endpoint;
    NSString *_lastCheckKey;
    NSURLSession *_session;
    NSURLSessionDataTask *_task;
    NSArray<ErhaiReleaseEntry *> *_newerReleases;
    ErhaiReleaseEntry *_currentRelease;
    NSString *_latestReleaseURL;
    BOOL _fetching;            // main thread only, as the next two
    BOOL _fromMirror;          // what is held came from a mirror: one version only
    NSTimeInterval _fetchedAt; // system uptime; 0: nothing yet

    NSWindow *_window;
    NSTextView *_textView;
    NSString *_shownMarkdown;
    ErhaiPillButton *_upgradeButton;
    void (^_upgrade)(void);    // of this opening of the list
    BOOL _upgradeOffered;
}

- (instancetype)initWithRepository:(NSString *)repository
                    currentVersion:(NSString *)currentVersion
                             title:(NSString *)title {
    self = [super init];
    if (!self) return nil;
    _currentVersion = [currentVersion copy];
    _title = [title copy];
    _releasesURL = [NSString stringWithFormat:@"https://github.com/%@/releases", repository];
    _endpoint = [NSString stringWithFormat:@"https://api.github.com/repos/%@/releases?per_page=10", repository];
    _lastCheckKey = [@"LastUpdateCheck." stringByAppendingString:repository];
    _state = ErhaiUpdateStateIdle;

    NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    cfg.URLCache = nil;
    cfg.HTTPCookieStorage = nil;
    cfg.HTTPCookieAcceptPolicy = NSHTTPCookieAcceptPolicyNever;
    cfg.HTTPShouldSetCookies = NO;
    cfg.URLCredentialStorage = nil;
    cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
    cfg.HTTPAdditionalHeaders = @{
        @"Accept": @"application/vnd.github+json",
        @"User-Agent": NSProcessInfo.processInfo.processName,
        @"Accept-Language": @"en",
    };
    _session = [NSURLSession sessionWithConfiguration:cfg];
    return self;
}

- (void)dealloc {
    [_session invalidateAndCancel];
}

- (NSString *)latestAvailableVersion {
    return _newerReleases.firstObject.displayVersion;
}

- (NSString *)latestHeadline {
    return _newerReleases.firstObject.headline;
}

- (void)setState:(ErhaiUpdateState)state {
    _state = state;
    if (self.onStateChange) self.onStateChange();
    [self refreshPanelText];
}

- (void)checkIfDue {
    if (_state == ErhaiUpdateStateChecking) return;
    double last = [[NSUserDefaults standardUserDefaults] doubleForKey:_lastCheckKey];
    double now = [[NSDate date] timeIntervalSince1970];
    if (last > 0 && (now - last) < kAutoCheckIntervalSec) return;
    [self checkNow];
}

- (void)checkNow {
    if (_state == ErhaiUpdateStateChecking) return;
    [self setState:ErhaiUpdateStateChecking];
    [self fetch];
}

// Without a word: the button keeps offering the version it has, and no answer changes nothing.
- (void)readAgainIfOld {
    if (!_fetchedAt) [self checkNow];
    else if (NSProcessInfo.processInfo.systemUptime - _fetchedAt >= kReadAgainSec) [self fetch];
}

- (void)fetch {
    if (_fetching) return;   // its answer also ends a check that was asked for meanwhile
    _fetching = YES;
    NSURL *url = [NSURL URLWithString:_endpoint];
    NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url];
    req.HTTPMethod = @"GET";
    req.timeoutInterval = 10.0;   // the mirrors come after it; the default is 60 s of "checking"
    req.cachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
    req.HTTPShouldHandleCookies = NO;

    __weak typeof(self) weakSelf = self;
    _task = [_session dataTaskWithRequest:req
                        completionHandler:^(NSData *data, NSURLResponse *response, NSError *error) {
        NSHTTPURLResponse *http = [response isKindOfClass:[NSHTTPURLResponse class]] ? (NSHTTPURLResponse *)response : nil;
        NSArray *json = nil;
        if (!error && http.statusCode == 200 && data.length > 0) {
            id obj = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
            if ([obj isKindOfClass:[NSArray class]]) json = (NSArray *)obj;
        }
        if (json) {
            dispatch_async(dispatch_get_main_queue(), ^{
                [weakSelf handleReleasesJSON:json fromMirror:NO];
            });
            return;
        }
        NSLog(@"Direct release API check failed (%@ / HTTP %ld); probing mirror fallback", error ?: @"unexpected response",
              (long)http.statusCode);
        dispatch_async(dispatch_get_main_queue(), ^{
            [weakSelf fetchFallbackViaMirrors];
        });
    }];
    [_task resume];
}

- (void)fetchFallbackViaMirrors {
    if (_state != ErhaiUpdateStateChecking && !_fromMirror) {   // a mirror knows less than what is held
        [self handleReleasesJSON:nil fromMirror:NO];
        return;
    }
    NSString *repo = [_releasesURL stringByReplacingOccurrencesOfString:@"https://github.com/" withString:@""];
    repo = [repo stringByReplacingOccurrencesOfString:@"/releases" withString:@""];
    NSArray<NSString *> *prefixes = @[@"https://ghfast.top/", @"https://gh-proxy.com/", @"https://ghproxy.net/", @""];
    [self probeMirrorIndex:0 prefixes:prefixes repository:repo];
}

- (void)probeMirrorIndex:(NSUInteger)index prefixes:(NSArray<NSString *> *)prefixes repository:(NSString *)repo {
    if (index >= prefixes.count) {
        dispatch_async(dispatch_get_main_queue(), ^{
            [self handleReleasesJSON:nil fromMirror:YES];
        });
        return;
    }
    NSString *prefix = prefixes[index];
    NSString *verURLStr = [NSString stringWithFormat:@"%@https://raw.githubusercontent.com/%@/main/VERSION", prefix, repo];
    NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:verURLStr]];
    req.HTTPMethod = @"GET";
    req.timeoutInterval = 6.0;
    req.cachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
    req.HTTPShouldHandleCookies = NO;

    __weak typeof(self) weakSelf = self;
    _task = [_session dataTaskWithRequest:req
                        completionHandler:^(NSData *data, NSURLResponse *response, NSError *error) {
        typeof(self) strongSelf = weakSelf;
        if (!strongSelf) return;
        NSHTTPURLResponse *http = [response isKindOfClass:[NSHTTPURLResponse class]] ? (NSHTTPURLResponse *)response : nil;
        NSString *ver = nil;
        if (!error && http.statusCode == 200 && data.length > 0 && data.length < 64) {
            ver = [[[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding]
                   stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
        }
        bool ok = false;
        if (ver.length > 0) {
            (void)erhai_version_compare_strings(ver.UTF8String, "0.0.0", &ok);
        }
        if (!ok) {
            [strongSelf probeMirrorIndex:index + 1 prefixes:prefixes repository:repo];
            return;
        }
        NSString *cleanVer = stripLeadingV(ver);
        NSString *tag = [NSString stringWithFormat:@"v%@", cleanVer];
        NSString *sumsURLStr = [NSString stringWithFormat:@"%@https://github.com/%@/releases/download/%@/PREBUILT-SHA256SUMS",
                                prefix, repo, tag];
        NSMutableURLRequest *sumsReq = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:sumsURLStr]];
        sumsReq.HTTPMethod = @"GET";
        sumsReq.timeoutInterval = 8.0;
        sumsReq.cachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
        sumsReq.HTTPShouldHandleCookies = NO;
        strongSelf->_task = [strongSelf->_session dataTaskWithRequest:sumsReq
                                                    completionHandler:^(NSData *sData, NSURLResponse *sResp, NSError *sErr) {
            typeof(self) self2 = weakSelf;
            if (!self2) return;
            NSHTTPURLResponse *sHttp = [sResp isKindOfClass:[NSHTTPURLResponse class]] ? (NSHTTPURLResponse *)sResp : nil;
            NSString *sumsText = (!sErr && sHttp.statusCode == 200 && sData.length > 0)
                ? [[NSString alloc] initWithData:sData encoding:NSUTF8StringEncoding] : nil;
            if (!sumsText || [sumsText rangeOfString:@"installer.img"].location == NSNotFound) {
                [self2 probeMirrorIndex:index + 1 prefixes:prefixes repository:repo];
                return;
            }
            NSString *notesURLStr = [NSString stringWithFormat:@"%@https://raw.githubusercontent.com/%@/main/docs/release-notes/%@.md",
                                     prefix, repo, tag];
            NSMutableURLRequest *notesReq = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:notesURLStr]];
            notesReq.HTTPMethod = @"GET";
            notesReq.timeoutInterval = 6.0;
            notesReq.cachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
            notesReq.HTTPShouldHandleCookies = NO;
            self2->_task = [self2->_session dataTaskWithRequest:notesReq
                                              completionHandler:^(NSData *nData, NSURLResponse *nResp, NSError *nErr) {
                typeof(self) self3 = weakSelf;
                if (!self3) return;
                NSHTTPURLResponse *nHttp = [nResp isKindOfClass:[NSHTTPURLResponse class]] ? (NSHTTPURLResponse *)nResp : nil;
                NSString *notes = (!nErr && nHttp.statusCode == 200 && nData.length > 0)
                    ? [[NSString alloc] initWithData:nData encoding:NSUTF8StringEncoding] : @"";
                NSArray *synthetic = @[@{
                    @"tag_name": tag,
                    @"body": notes ?: @"",
                    @"html_url": [NSString stringWithFormat:@"https://github.com/%@/releases/tag/%@", repo, tag],
                    @"draft": @NO,
                }];
                dispatch_async(dispatch_get_main_queue(), ^{
                    [self3 handleReleasesJSON:synthetic fromMirror:YES];
                });
            }];
            [self2->_task resume];
        }];
        [strongSelf->_task resume];
    }];
    [_task resume];
}

- (void)handleReleasesJSON:(NSArray *)json fromMirror:(BOOL)fromMirror {
    _task = nil;
    _fetching = NO;
    if (!json) {
        if (_state == ErhaiUpdateStateChecking) [self setState:ErhaiUpdateStateFailed];
        return;
    }

    const char *curCStr = _currentVersion.UTF8String;
    NSMutableArray<ErhaiReleaseEntry *> *newer = [NSMutableArray array];
    ErhaiReleaseEntry *currentMatch = nil;

    for (id item in json) {
        if (![item isKindOfClass:[NSDictionary class]]) continue;
        NSDictionary *dict = (NSDictionary *)item;
        if ([dict[@"draft"] isKindOfClass:[NSNumber class]] && [dict[@"draft"] boolValue]) continue;
        NSString *tag = [dict[@"tag_name"] isKindOfClass:[NSString class]] ? dict[@"tag_name"] : nil;
        if (tag.length == 0) continue;

        ErhaiReleaseEntry *entry = [[ErhaiReleaseEntry alloc] init];
        entry.tagName = tag;
        entry.displayVersion = stripLeadingV(tag);
        NSString *headline = nil;
        entry.changes = ErhaiReleaseChanges([dict[@"body"] isKindOfClass:[NSString class]] ? dict[@"body"] : @"", &headline);
        entry.headline = headline;
        entry.htmlURL = [dict[@"html_url"] isKindOfClass:[NSString class]] ? dict[@"html_url"] : _releasesURL;

        bool ok = false;
        int cmp = erhai_version_compare_strings(tag.UTF8String, curCStr, &ok);
        if (!ok) continue;
        if (cmp > 0) {
            [newer addObject:entry];
        } else if (cmp == 0 && !currentMatch) {
            currentMatch = entry;
        }
    }

    [newer sortUsingComparator:^NSComparisonResult(ErhaiReleaseEntry *a, ErhaiReleaseEntry *b) {
        bool ok = false;
        int cmp = erhai_version_compare_strings(a.tagName.UTF8String, b.tagName.UTF8String, &ok);
        if (!ok || cmp == 0) return NSOrderedSame;
        return cmp > 0 ? NSOrderedAscending : NSOrderedDescending;
    }];

    _newerReleases = newer;
    _currentRelease = currentMatch;
    _latestReleaseURL = newer.firstObject.htmlURL ?: currentMatch.htmlURL ?: _releasesURL;
    _fromMirror = fromMirror;
    _fetchedAt = NSProcessInfo.processInfo.systemUptime;
    [[NSUserDefaults standardUserDefaults] setDouble:[[NSDate date] timeIntervalSince1970]
                                              forKey:_lastCheckKey];

    [self setState:newer.count > 0 ? ErhaiUpdateStateAvailable : ErhaiUpdateStateUpToDate];
}

// An NSWindow, as the settings window: a panel hides while macOS refuses to make the app active.
- (void)ensureWindow {
    if (_window) return;
    _window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 760, 640)
                                          styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                     NSWindowStyleMaskResizable | NSWindowStyleMaskFullSizeContentView)
                                            backing:NSBackingStoreBuffered
                                              defer:NO];
    _window.title = [NSString stringWithFormat:L(@"changelog.title"), _title];
    _window.titleVisibility = NSWindowTitleHidden;
    _window.titlebarAppearsTransparent = YES;
    _window.minSize = NSMakeSize(420, 320);
    _window.releasedWhenClosed = NO;
    _window.collectionBehavior |= NSWindowCollectionBehaviorMoveToActiveSpace | NSWindowCollectionBehaviorFullScreenAuxiliary;
    _window.accessibilityIdentifier = @"changelog.window";
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(placeWindow)
                                               name:NSApplicationDidChangeScreenParametersNotification object:nil];

    NSTextField *heading = [NSTextField labelWithString:_window.title];
    heading.font = [NSFont systemFontOfSize:20.0 weight:NSFontWeightSemibold];
    heading.lineBreakMode = NSLineBreakByTruncatingTail;
    [heading setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    ErhaiPillButton *close = [ErhaiPillButton pillWithTitle:@""];
    close.target = _window;
    close.action = @selector(performClose:);
    close.accessibilityIdentifier = @"changelog.close";
    close.accessibilityLabel = L(@"changelog.close");
    close.keyEquivalent = @"\e";
    NSImageSymbolConfiguration *look = [[NSImageSymbolConfiguration configurationWithPointSize:14.0 weight:NSFontWeightBold]
        configurationByApplyingConfiguration:[NSImageSymbolConfiguration configurationWithPaletteColors:@[NSColor.secondaryLabelColor]]];
    close.image = [[NSImage imageWithSystemSymbolName:@"xmark" accessibilityDescription:nil] imageWithSymbolConfiguration:look];

    NSScrollView *scroll = [[NSScrollView alloc] initWithFrame:NSMakeRect(0, 0, 760, 500)];
    scroll.hasVerticalScroller = YES;
    scroll.autohidesScrollers = YES;
    scroll.drawsBackground = NO;
    // Not selectable: a finger that moves over the text can only scroll it.
    _textView = [[NSTextView alloc] initWithFrame:NSMakeRect(0, 0, scroll.contentSize.width, scroll.contentSize.height)];
    _textView.editable = NO;
    _textView.selectable = NO;
    _textView.drawsBackground = NO;
    _textView.textContainerInset = NSMakeSize(27.0, 8.0);
    _textView.maxSize = NSMakeSize(FLT_MAX, FLT_MAX);
    _textView.verticallyResizable = YES;
    _textView.horizontallyResizable = NO;
    _textView.autoresizingMask = NSViewWidthSizable;
    _textView.textContainer.widthTracksTextView = YES;
    _textView.accessibilityIdentifier = @"changelog.text";
    scroll.documentView = _textView;

    NSBox *line = [[NSBox alloc] init];
    line.boxType = NSBoxSeparator;

    _upgradeButton = [ErhaiPillButton pillWithTitle:L(@"changelog.upgrade")];
    _upgradeButton.target = self;
    _upgradeButton.action = @selector(upgrade:);
    _upgradeButton.accessibilityIdentifier = @"changelog.upgrade";
    _upgradeButton.primary = YES;
    _upgradeButton.keyEquivalent = @"\r";
    ErhaiPillButton *page = [ErhaiPillButton pillWithTitle:L(@"changelog.releasesPage")];
    page.target = self;
    page.action = @selector(openReleasesPage:);
    page.accessibilityIdentifier = @"changelog.releases";
    NSStackView *buttons = [NSStackView stackViewWithViews:@[_upgradeButton, page]];
    buttons.spacing = 12.0;

    NSView *root = _window.contentView;
    for (NSView *view in @[heading, close, scroll, line, buttons]) {
        view.translatesAutoresizingMaskIntoConstraints = NO;
        [root addSubview:view];
    }
    [NSLayoutConstraint activateConstraints:@[
        [heading.leadingAnchor constraintEqualToAnchor:root.leadingAnchor constant:84.0],   // the window's own buttons
        [heading.trailingAnchor constraintLessThanOrEqualToAnchor:close.leadingAnchor constant:-12.0],
        [heading.centerYAnchor constraintEqualToAnchor:close.centerYAnchor],
        [close.topAnchor constraintEqualToAnchor:root.topAnchor constant:10.0],
        [close.trailingAnchor constraintEqualToAnchor:root.trailingAnchor constant:-16.0],
        [scroll.topAnchor constraintEqualToAnchor:close.bottomAnchor constant:10.0],
        [scroll.leadingAnchor constraintEqualToAnchor:root.leadingAnchor],
        [scroll.trailingAnchor constraintEqualToAnchor:root.trailingAnchor],
        [scroll.bottomAnchor constraintEqualToAnchor:line.topAnchor],
        [line.leadingAnchor constraintEqualToAnchor:root.leadingAnchor],
        [line.trailingAnchor constraintEqualToAnchor:root.trailingAnchor],
        [line.bottomAnchor constraintEqualToAnchor:buttons.topAnchor constant:-14.0],
        [buttons.leadingAnchor constraintEqualToAnchor:root.leadingAnchor constant:32.0],
        [buttons.bottomAnchor constraintEqualToAnchor:root.bottomAnchor constant:-14.0],
    ]];
}

// Where the settings window stands: in the middle, high on the screen. Also after the tablet was turned or its display scaled.
- (void)placeWindow {
    NSScreen *screen = NSScreen.mainScreen ?: NSScreen.screens.firstObject;
    if (!screen) return;
    NSRect area = screen.visibleFrame;
    CGFloat w = MIN(760.0, NSWidth(area) - 16.0), h = MIN(640.0, NSHeight(area) - 16.0);
    [_window setFrame:NSMakeRect(round(NSMidX(area) - w / 2.0), NSMaxY(area) - MIN(24.0, NSHeight(area) - h) - h, w, h) display:YES];
}

- (void)refreshPanelText {
    if (!_window) return;
    _upgradeButton.hidden = !_upgradeOffered && !_newerReleases.count;
    NSMutableString *markdown = [NSMutableString string];
    NSArray<ErhaiReleaseEntry *> *shown = _newerReleases.count ? _newerReleases : _currentRelease ? @[_currentRelease] : @[];
    for (ErhaiReleaseEntry *r in shown)
        [markdown appendFormat:@"# v%@\n\n%@\n\n", r.displayVersion, r.changes.length ? r.changes : L(@"changelog.emptyBody")];
    if (!shown.count) {
        if (_state == ErhaiUpdateStateChecking) [markdown appendString:L(@"changelog.loading")];
        else if (_state == ErhaiUpdateStateFailed) [markdown appendString:L(@"changelog.fetchFailed")];
        else [markdown appendFormat:L(@"changelog.notFoundForVersion"), _currentVersion];
    }
    if ([markdown isEqualToString:_shownMarkdown]) return;   // read again and still the same: the text stays where the finger left it
    _shownMarkdown = [markdown copy];
    [_textView.textStorage setAttributedString:renderMarkdownDocument(markdown)];
}

- (void)showChangelogWithUpgrade:(void (^)(void))upgrade offered:(BOOL)offered {
    [self ensureWindow];
    _upgrade = [upgrade copy];
    _upgradeOffered = offered;
    [self readAgainIfOld];
    [self refreshPanelText];
    if (!_window.visible) [self placeWindow];
    [_textView scrollToBeginningOfDocument:nil];
    [NSApp activateIgnoringOtherApps:YES];
    [_window makeKeyAndOrderFront:nil];
    [_window orderFrontRegardless];   // macOS may refuse the activation
}

- (void)closeChangelog {
    [_window orderOut:nil];
}

- (void)upgrade:(id)sender {
    (void)sender;
    [self closeChangelog];
    if (_upgrade) _upgrade();
}

- (void)openReleasesPage:(id)sender {
    (void)sender;
    NSURL *url = [NSURL URLWithString:_latestReleaseURL ?: _releasesURL];
    if (url) [[NSWorkspace sharedWorkspace] openURL:url];
}

@end
