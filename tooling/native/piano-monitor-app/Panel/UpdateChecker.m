// SPDX-License-Identifier: BSD-2-Clause-Patent
// GitHub Releases update checker and Markdown release notes NSPanel.
// Uses an ephemeral NSURLSession with fixed, non-identifying headers and no cookies or disk cache.
#import "UpdateChecker.h"
#import "ErhaiVersion.h"
#import "StatusFormat.h"

static const NSTimeInterval kAutoCheckIntervalSec = 86400.0;

@interface ErhaiReleaseEntry : NSObject
@property (nonatomic, copy) NSString *tagName;
@property (nonatomic, copy) NSString *displayVersion;
@property (nonatomic, copy) NSString *name;
@property (nonatomic, copy) NSString *body;
@property (nonatomic, copy) NSString *htmlURL;
@end

static NSString *stripLeadingV(NSString *tag) {
    if (tag.length > 1 && ([tag hasPrefix:@"v"] || [tag hasPrefix:@"V"])) {
        return [tag substringFromIndex:1];
    }
    return tag;
}

static NSAttributedString *renderMarkdownDocument(NSString *markdown) {
    NSMutableAttributedString *doc = [[NSMutableAttributedString alloc] init];
    NSFont *bodyFont = [NSFont systemFontOfSize:13.0];
    NSFont *h2Font = [NSFont boldSystemFontOfSize:16.0];
    NSFont *h3Font = [NSFont boldSystemFontOfSize:14.0];
    NSColor *textColor = [NSColor labelColor];

    NSAttributedStringMarkdownParsingOptions *opts = [[NSAttributedStringMarkdownParsingOptions alloc] init];
    opts.interpretedSyntax = NSAttributedStringMarkdownInterpretedSyntaxInlineOnlyPreservingWhitespace;
    opts.failurePolicy = NSAttributedStringMarkdownParsingFailureReturnPartiallyParsedIfPossible;

    NSArray<NSString *> *lines = [markdown componentsSeparatedByString:@"\n"];
    for (NSUInteger i = 0; i < lines.count; ++i) {
        NSString *line = lines[i];
        if ([line hasSuffix:@"\r"]) {
            line = [line substringToIndex:line.length - 1];
        }
        NSFont *lineFont = bodyFont;
        NSString *content = line;
        CGFloat spaceBefore = 0.0;
        CGFloat spaceAfter = 3.0;
        CGFloat headIndent = 0.0;

        if ([line hasPrefix:@"### "]) {
            lineFont = h3Font;
            content = [line substringFromIndex:4];
            spaceBefore = doc.length > 0 ? 10.0 : 0.0;
            spaceAfter = 4.0;
        } else if ([line hasPrefix:@"## "]) {
            lineFont = h2Font;
            content = [line substringFromIndex:3];
            spaceBefore = doc.length > 0 ? 14.0 : 0.0;
            spaceAfter = 6.0;
        } else if ([line hasPrefix:@"# "]) {
            lineFont = h2Font;
            content = [line substringFromIndex:2];
            spaceBefore = doc.length > 0 ? 14.0 : 0.0;
            spaceAfter = 6.0;
        } else if ([line hasPrefix:@"- "] || [line hasPrefix:@"* "]) {
            content = [@"• " stringByAppendingString:[line substringFromIndex:2]];
            headIndent = 14.0;
        } else if ([line hasPrefix:@"  - "] || [line hasPrefix:@"  * "]) {
            content = [@"  ◦ " stringByAppendingString:[line substringFromIndex:4]];
            headIndent = 24.0;
        }

        NSError *err = nil;
        NSAttributedString *parsed = [[NSAttributedString alloc] initWithMarkdownString:content
                                                                                options:opts
                                                                                baseURL:nil
                                                                                  error:&err];
        NSMutableAttributedString *styled = parsed
            ? [[NSMutableAttributedString alloc] initWithAttributedString:parsed]
            : [[NSMutableAttributedString alloc] initWithString:content];

        NSRange fullRange = NSMakeRange(0, styled.length);
        NSMutableParagraphStyle *ps = [[NSMutableParagraphStyle alloc] init];
        ps.paragraphSpacingBefore = spaceBefore;
        ps.paragraphSpacing = spaceAfter;
        ps.headIndent = headIndent;
        ps.lineHeightMultiple = 1.15;

        [styled addAttribute:NSForegroundColorAttributeName value:textColor range:fullRange];
        [styled addAttribute:NSParagraphStyleAttributeName value:ps range:fullRange];

        [styled enumerateAttribute:NSFontAttributeName
                           inRange:fullRange
                           options:0
                        usingBlock:^(id val, NSRange r, BOOL *stop) {
            (void)stop;
            NSFont *existing = [val isKindOfClass:[NSFont class]] ? (NSFont *)val : nil;
            NSFontTraitMask traits = existing ? [[NSFontManager sharedFontManager] traitsOfFont:existing] : 0;
            NSFont *target = lineFont;
            if (existing && (existing.fontDescriptor.symbolicTraits & NSFontDescriptorTraitMonoSpace)) {
                target = [NSFont monospacedSystemFontOfSize:lineFont.pointSize - 0.5 weight:NSFontWeightRegular];
            } else {
                if (traits & NSBoldFontMask) {
                    target = [[NSFontManager sharedFontManager] convertFont:target toHaveTrait:NSBoldFontMask];
                }
                if (traits & NSItalicFontMask) {
                    target = [[NSFontManager sharedFontManager] convertFont:target toHaveTrait:NSItalicFontMask];
                }
            }
            [styled addAttribute:NSFontAttributeName value:target range:r];
        }];

        [doc appendAttributedString:styled];
        if (i + 1 < lines.count) {
            [doc appendAttributedString:[[NSAttributedString alloc] initWithString:@"\n"
                                                                        attributes:@{NSFontAttributeName: bodyFont}]];
        }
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

@implementation ErhaiUpdateController {
    NSString *_currentVersion;
    NSString *_title;
    NSString *_hint;
    NSURL *_upgradeURL;
    NSString *_releasesURL;
    NSString *_endpoint;
    NSString *_lastCheckKey;
    NSURLSession *_session;
    NSURLSessionDataTask *_task;
    NSArray<ErhaiReleaseEntry *> *_newerReleases;
    ErhaiReleaseEntry *_currentRelease;
    NSString *_latestReleaseURL;
    BOOL _hasFetched;

    NSPanel *_panel;
    NSTextView *_textView;
}

- (instancetype)initWithRepository:(NSString *)repository
                    currentVersion:(NSString *)currentVersion
                             title:(NSString *)title
                              hint:(NSString *)hint
                        upgradeURL:(NSURL *)upgradeURL {
    self = [super init];
    if (!self) return nil;
    _currentVersion = [currentVersion copy];
    _title = [title copy];
    _hint = [hint copy];
    _upgradeURL = [upgradeURL copy];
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

- (void)setState:(ErhaiUpdateState)state {
    _state = state;
    if (self.onStateChange) self.onStateChange();
    if (_panel.visible) [self refreshPanelText];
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
                [weakSelf handleReleasesJSON:json];
            });
            return;
        }
        NSLog(@"Direct release API check failed (%@ / HTTP %ld); probing mirror fallback", error ?: @"unexpected response",
              (long)http.statusCode);
        [weakSelf fetchFallbackViaMirrors];
    }];
    [_task resume];
}

- (void)fetchFallbackViaMirrors {
    NSString *repo = [_releasesURL stringByReplacingOccurrencesOfString:@"https://github.com/" withString:@""];
    repo = [repo stringByReplacingOccurrencesOfString:@"/releases" withString:@""];
    NSArray<NSString *> *prefixes = @[@"https://ghfast.top/", @"https://gh-proxy.com/", @"https://ghproxy.net/", @""];
    [self probeMirrorIndex:0 prefixes:prefixes repository:repo];
}

- (void)probeMirrorIndex:(NSUInteger)index prefixes:(NSArray<NSString *> *)prefixes repository:(NSString *)repo {
    if (index >= prefixes.count) {
        dispatch_async(dispatch_get_main_queue(), ^{
            [self handleReleasesJSON:nil];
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
                    @"name": [NSString stringWithFormat:@"UniXNU Piano %@", tag],
                    @"body": notes ?: @"",
                    @"html_url": [NSString stringWithFormat:@"https://github.com/%@/releases/tag/%@", repo, tag],
                    @"draft": @NO,
                }];
                dispatch_async(dispatch_get_main_queue(), ^{
                    [self3 handleReleasesJSON:synthetic];
                });
            }];
            [self2->_task resume];
        }];
        [strongSelf->_task resume];
    }];
    [_task resume];
}

- (void)handleReleasesJSON:(NSArray *)json {
    _task = nil;
    if (!json) {
        [self setState:ErhaiUpdateStateFailed];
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
        entry.name = [dict[@"name"] isKindOfClass:[NSString class]] ? dict[@"name"] : tag;
        entry.body = [dict[@"body"] isKindOfClass:[NSString class]] ? dict[@"body"] : @"";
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
    _hasFetched = YES;
    [[NSUserDefaults standardUserDefaults] setDouble:[[NSDate date] timeIntervalSince1970]
                                              forKey:_lastCheckKey];

    [self setState:newer.count > 0 ? ErhaiUpdateStateAvailable : ErhaiUpdateStateUpToDate];
}

- (void)ensurePanel {
    if (_panel) return;
    NSRect frame = NSMakeRect(0, 0, 560, 480);
    _panel = [[NSPanel alloc] initWithContentRect:frame
                                        styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                   NSWindowStyleMaskResizable)
                                          backing:NSBackingStoreBuffered
                                            defer:NO];
    _panel.title = [NSString stringWithFormat:L(@"changelog.title"), _title];
    _panel.minSize = NSMakeSize(420, 320);
    _panel.releasedWhenClosed = NO;
    _panel.accessibilityIdentifier = @"changelog.window";

    NSView *root = _panel.contentView;
    const CGFloat footerH = 68.0;

    NSScrollView *scroll = [[NSScrollView alloc] initWithFrame:NSMakeRect(0, footerH, frame.size.width,
                                                                          frame.size.height - footerH)];
    scroll.hasVerticalScroller = YES;
    scroll.autohidesScrollers = YES;
    scroll.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    scroll.drawsBackground = YES;
    scroll.backgroundColor = [NSColor textBackgroundColor];

    _textView = [[NSTextView alloc] initWithFrame:NSMakeRect(0, 0, scroll.contentSize.width,
                                                             scroll.contentSize.height)];
    _textView.editable = NO;
    _textView.selectable = YES;
    _textView.drawsBackground = YES;
    _textView.backgroundColor = [NSColor textBackgroundColor];
    _textView.textContainerInset = NSMakeSize(16.0, 14.0);
    _textView.minSize = NSMakeSize(0.0, scroll.contentSize.height);
    _textView.maxSize = NSMakeSize(FLT_MAX, FLT_MAX);
    _textView.verticallyResizable = YES;
    _textView.horizontallyResizable = NO;
    _textView.autoresizingMask = NSViewWidthSizable;
    _textView.textContainer.containerSize = NSMakeSize(scroll.contentSize.width - 32.0, FLT_MAX);
    _textView.textContainer.widthTracksTextView = YES;
    scroll.documentView = _textView;
    [root addSubview:scroll];

    NSBox *sep = [[NSBox alloc] initWithFrame:NSMakeRect(0, footerH - 1.0, frame.size.width, 1.0)];
    sep.boxType = NSBoxSeparator;
    sep.autoresizingMask = NSViewWidthSizable | NSViewMaxYMargin;
    [root addSubview:sep];

    NSTextField *hint = [NSTextField labelWithString:_hint];
    hint.font = [NSFont systemFontOfSize:12.0];
    hint.textColor = [NSColor secondaryLabelColor];
    hint.frame = NSMakeRect(16, 40, frame.size.width - 32, 18);
    hint.autoresizingMask = NSViewWidthSizable | NSViewMaxYMargin;
    [root addSubview:hint];

    CGFloat buttonX = 16;
    if (self.onUpgradeAction) {
        NSButton *upgradeBtn = [NSButton buttonWithTitle:L(@"changelog.restartUpgrade")
                                                  target:self
                                                  action:@selector(triggerOnlineUpgrade:)];
        upgradeBtn.bezelStyle = NSBezelStyleRounded;
        upgradeBtn.accessibilityIdentifier = @"changelog.upgrade";
        if (@available(macOS 11.0, *)) {
            upgradeBtn.bezelColor = [NSColor controlAccentColor];
        }
        upgradeBtn.keyEquivalent = @"\r";
        [upgradeBtn sizeToFit];
        upgradeBtn.frame = NSMakeRect(buttonX, 10, upgradeBtn.frame.size.width + 12, 24);
        upgradeBtn.autoresizingMask = NSViewMaxXMargin | NSViewMaxYMargin;
        [root addSubview:upgradeBtn];
        buttonX = NSMaxX(upgradeBtn.frame) + 8;
    }

    if (_upgradeURL) {
        NSButton *guideBtn = [NSButton buttonWithTitle:L(@"changelog.upgradeGuide")
                                                target:self
                                                action:@selector(openUpgradeGuide:)];
        guideBtn.bezelStyle = NSBezelStyleRounded;
        guideBtn.accessibilityIdentifier = @"changelog.guide";
        [guideBtn sizeToFit];
        guideBtn.frame = NSMakeRect(buttonX, 10, guideBtn.frame.size.width + 8, 24);
        guideBtn.autoresizingMask = NSViewMaxXMargin | NSViewMaxYMargin;
        [root addSubview:guideBtn];
        buttonX = NSMaxX(guideBtn.frame) + 8;
    }

    NSButton *releasesBtn = [NSButton buttonWithTitle:L(@"changelog.releasesPage")
                                               target:self
                                               action:@selector(openReleasesPage:)];
    releasesBtn.bezelStyle = NSBezelStyleRounded;
    releasesBtn.accessibilityIdentifier = @"changelog.releases";
    [releasesBtn sizeToFit];
    releasesBtn.frame = NSMakeRect(buttonX, 10, releasesBtn.frame.size.width + 8, 24);
    releasesBtn.autoresizingMask = NSViewMaxXMargin | NSViewMaxYMargin;
    [root addSubview:releasesBtn];

    [_panel center];
}

- (void)refreshPanelText {
    if (!_textView) return;
    NSString *markdown = nil;
    if (_state == ErhaiUpdateStateChecking && !_hasFetched) {
        markdown = L(@"changelog.loading");
    } else if (_newerReleases.count > 0) {
        NSMutableString *buf = [NSMutableString string];
        for (NSUInteger i = 0; i < _newerReleases.count; ++i) {
            ErhaiReleaseEntry *r = _newerReleases[i];
            if (i > 0) [buf appendString:@"\n\n"];
            [buf appendFormat:@"## %@\n\n%@", r.name.length > 0 ? r.name : r.tagName,
             r.body.length > 0 ? r.body : L(@"changelog.emptyBody")];
        }
        markdown = buf;
    } else if (_currentRelease) {
        markdown = [NSString stringWithFormat:@"## %@\n\n%@",
                    _currentRelease.name.length > 0 ? _currentRelease.name : _currentRelease.tagName,
                    _currentRelease.body.length > 0 ? _currentRelease.body : L(@"changelog.emptyBody")];
    } else if (_state == ErhaiUpdateStateFailed) {
        markdown = L(@"changelog.fetchFailed");
    } else {
        markdown = [NSString stringWithFormat:L(@"changelog.notFoundForVersion"), _currentVersion];
    }

    [_textView.textStorage setAttributedString:renderMarkdownDocument(markdown)];
    [_textView scrollToBeginningOfDocument:nil];
}

- (void)showChangelogPanel {
    [self ensurePanel];
    if (!_hasFetched && _state != ErhaiUpdateStateChecking) {
        [self checkNow];
    }
    [self refreshPanelText];
    _panel.collectionBehavior |= NSWindowCollectionBehaviorMoveToActiveSpace | NSWindowCollectionBehaviorFullScreenAuxiliary;
    [NSApp activateIgnoringOtherApps:YES];
    [_panel makeKeyAndOrderFront:nil];
    [_panel orderFrontRegardless];   // macOS may refuse the activation
}

- (void)triggerOnlineUpgrade:(id)sender {
    (void)sender;
    [_panel orderOut:nil];
    if (self.onUpgradeAction) self.onUpgradeAction();
}

- (void)openUpgradeGuide:(id)sender {
    (void)sender;
    [[NSWorkspace sharedWorkspace] openURL:_upgradeURL];
}

- (void)openReleasesPage:(id)sender {
    (void)sender;
    NSURL *url = [NSURL URLWithString:_latestReleaseURL ?: _releasesURL];
    if (url) [[NSWorkspace sharedWorkspace] openURL:url];
}

@end
