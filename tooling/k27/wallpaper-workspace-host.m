// SPDX-License-Identifier: GPL-2.0-or-later
// test-still-wallpaper.py supplies a temporary store. Only the private notification center below is used.
#define main helper_main
#include "piano-wallpaper-sync.m"
#undef main
@interface FakeWorkspace : NSObject
@property NSNotificationCenter *notificationCenter;
@property NSString *bundleIdentifier;
@end
@implementation FakeWorkspace
- (id)frontmostApplication { return self; }
@end
int main(int argc, const char **argv) {
  @autoreleasepool {
    if (argc != 2) return 2;
    NSString *wpDir = [NSString stringWithUTF8String:argv[1]];
    NSString *index = [wpDir stringByAppendingPathComponent:@"Store/Index.plist"];
    NSString *log = [wpDir stringByAppendingPathComponent:@"events"];
    FakeWorkspace *w = [FakeWorkspace new];
    w.notificationCenter = [NSNotificationCenter new];
    w.bundleIdentifier = @"com.apple.finder";
    NSArray *steps = @[
      @[NSWorkspaceWillLaunchApplicationNotification, @"com.apple.systempreferences"],
      @[NSWorkspaceDidActivateApplicationNotification, @"com.apple.systempreferences"],
      @[NSWorkspaceScreensDidSleepNotification, @""],
      @[NSWorkspaceDidActivateApplicationNotification, @"com.apple.systempreferences"],
      @[NSWorkspaceDidActivateApplicationNotification, @"com.apple.finder"],
      @[NSWorkspaceSessionDidResignActiveNotification, @""],
      @[NSWorkspaceDidActivateApplicationNotification, @"com.apple.systempreferences"],
      @[NSWorkspaceSessionDidBecomeActiveNotification, @"com.apple.finder"],
    ];
    __block NSUInteger i = 0;
    [NSTimer scheduledTimerWithTimeInterval:0.5 repeats:YES block:^(NSTimer *t) {
      (void)t;
      if (i == steps.count) exit(0);
      NSArray *step = steps[i++];
      w.bundleIdentifier = step[1];
      [w.notificationCenter postNotificationName:step[0] object:nil userInfo:@{NSWorkspaceApplicationKey:w}];
    }];
    followStore(wpDir, index, YES, log, (NSWorkspace *)w);
    return 1;
  }
}
