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
    NSString *home = [NSString stringWithUTF8String:argv[1]];
    NSString *wpDir = [home stringByAppendingPathComponent:@"Library/Application Support/com.apple.wallpaper"];
    NSString *index = [wpDir stringByAppendingPathComponent:@"Store/Index.plist"];
    NSString *log = [wpDir stringByAppendingPathComponent:@"events"];
    FakeWorkspace *w = [FakeWorkspace new];
    w.notificationCenter = [NSNotificationCenter new];
    w.bundleIdentifier = @"com.apple.finder";
    __block int when = 1;
    // A still picture chosen anew, in the shape without an idle part.
    void (^choose)(void) = ^{
      NSMutableDictionary *store = [loadPlistFile(index) mutableCopy];
      NSDictionary *scope = store[@"AllSpacesAndDisplays"];
      NSMutableDictionary *desktop = [scope[@"Linked"] mutableCopy];
      if (!desktop) exit(3);   // the repair before this step is missing
      desktop[@"LastSet"] = [NSDate dateWithTimeIntervalSince1970:++when];
      store[@"AllSpacesAndDisplays"] = @{@"Type": @"desktop", @"Desktop": desktop};
      writeBinaryPlistAtomic(store, index, 0644);
    };
    NSString *settings = @"com.apple.systempreferences";
    NSArray *steps = @[
      @[@"settings", NSWorkspaceDidActivateApplicationNotification, settings], @[@"chosen"],
      @[@"finder", NSWorkspaceDidActivateApplicationNotification, @"com.apple.finder"],
      @[@"settings", NSWorkspaceDidActivateApplicationNotification, settings], @[@"chosen"],
      @[@"sleep", NSWorkspaceScreensDidSleepNotification, @""],
      @[@"settings", NSWorkspaceDidActivateApplicationNotification, settings], @[@"chosen"],
      @[@"quit", NSWorkspaceDidTerminateApplicationNotification, settings],
    ];
    __block NSUInteger i = 0;
    [NSTimer scheduledTimerWithTimeInterval:0.7 repeats:YES block:^(NSTimer *t) {
      (void)t;
      if (i == steps.count) exit(0);
      NSArray *step = steps[i++];
      appendTestLog(log, step[0]);
      if (step.count == 1) { choose(); return; }
      w.bundleIdentifier = step[2];
      [w.notificationCenter postNotificationName:step[1] object:nil userInfo:@{NSWorkspaceApplicationKey:w}];
    }];
    followStore(home, nil, YES, log, (NSWorkspace *)w);
    return 1;
  }
}
