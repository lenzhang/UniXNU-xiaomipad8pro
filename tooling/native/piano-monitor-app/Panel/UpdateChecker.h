// SPDX-License-Identifier: BSD-2-Clause-Patent
// Privacy-preserving GitHub Releases update checker and release notes panel, one per project.
#import <AppKit/AppKit.h>

NS_ASSUME_NONNULL_BEGIN

typedef NS_ENUM(NSInteger, ErhaiUpdateState) {
    ErhaiUpdateStateIdle = 0,
    ErhaiUpdateStateChecking,
    ErhaiUpdateStateUpToDate,
    ErhaiUpdateStateAvailable,
    ErhaiUpdateStateFailed,
};

// The question before an upgrade: title, text and button. It says so when the installed version would only be installed again.
// offered: the home server has an update of its own.
NSArray<NSString *> *ErhaiUpgradeQuestion(ErhaiUpdateState state, BOOL offered, NSString *_Nullable installed);

// "v1.3.11 → v1.3.12" for the pages of an upgrade, so that a photo of one says both; the same version again, or one not known: the other alone.
NSString *ErhaiUpgradeVersions(NSString *_Nullable installed, NSString *_Nullable target);

// What a release text says of the changes: without its download table, its warnings and how to update. A text in no known frame is
// returned whole. headline: its bold first line as plain text, or nil.
NSString *ErhaiReleaseChanges(NSString *body, NSString *_Nullable *_Nullable headline);

@interface ErhaiUpdateController : NSObject

@property (nonatomic, readonly) ErhaiUpdateState state;
@property (nonatomic, readonly, copy, nullable) NSString *latestAvailableVersion;
@property (nonatomic, readonly, copy, nullable) NSString *latestHeadline;   // of that version
@property (nonatomic, copy, nullable) void (^onStateChange)(void);

// repository is "owner/repo"; a development build, without a version, has no updater.
- (instancetype)initWithRepository:(NSString *)repository
                    currentVersion:(NSString *)currentVersion
                             title:(NSString *)title;
- (void)checkIfDue;
- (void)checkNow;
// The list of what is new. upgrade is what its button does in this opening; the button shows while a newer version is known, or offered.
- (void)showChangelogWithUpgrade:(void (^)(void))upgrade offered:(BOOL)offered;
- (void)closeChangelog;

@end

NS_ASSUME_NONNULL_END
