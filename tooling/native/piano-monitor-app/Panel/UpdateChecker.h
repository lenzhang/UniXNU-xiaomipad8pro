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

@interface ErhaiUpdateController : NSObject

@property (nonatomic, readonly) ErhaiUpdateState state;
@property (nonatomic, readonly, copy, nullable) NSString *latestAvailableVersion;
@property (nonatomic, copy, nullable) void (^onStateChange)(void);
@property (nonatomic, copy, nullable) void (^onUpgradeAction)(void);

// repository is "owner/repo"; a development build, without a version, has no updater.
- (instancetype)initWithRepository:(NSString *)repository
                    currentVersion:(NSString *)currentVersion
                             title:(NSString *)title
                              hint:(NSString *)hint
                        upgradeURL:(nullable NSURL *)upgradeURL;
- (void)checkIfDue;
- (void)checkNow;
- (void)showChangelogPanel;

@end

NS_ASSUME_NONNULL_END
