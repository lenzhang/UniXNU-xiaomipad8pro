// SPDX-License-Identifier: GPL-2.0-or-later
// Exercise the window entry point without an application session or an extension manager.
#import <AppKit/AppKit.h>
#import <SystemExtensions/SystemExtensions.h>
#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #expr); exit(1); } } while (0)

@class TestMenu;
@interface TestItem : NSObject
@property(copy) NSString *title, *keyEquivalent;
@property SEL action;
@property(weak) id target;
@property NSEventModifierFlags keyEquivalentModifierMask;
@property(strong) TestMenu *submenu;
@end
@implementation TestItem
@end

@interface TestMenu : NSObject
@property(strong) NSMutableArray<TestItem *> *items;
@end
@implementation TestMenu
- (instancetype)initWithTitle:(NSString *)title
{
  if ((self = [super init])) _items = [NSMutableArray array];
  return self;
}
- (TestItem *)addItemWithTitle:(NSString *)title action:(SEL)action keyEquivalent:(NSString *)key
{
  TestItem *item = [TestItem new];
  item.title = title;
  item.action = action;
  item.keyEquivalent = key;
  [self.items addObject:item];
  return item;
}
@end

@interface TestApp : NSObject
@property(weak) id delegate;
@property(strong) TestMenu *mainMenu;
@property BOOL regular, running, active;
@end
static TestApp *app;
@implementation TestApp
+ (instancetype)sharedApplication { return app; }
- (BOOL)setActivationPolicy:(NSApplicationActivationPolicy)policy
{
  return self.regular = (policy == NSApplicationActivationPolicyRegular);
}
- (void)run { self.running = YES; }
- (void)activate { self.active = YES; }
- (void)terminate:(id)sender { self.running = NO; }
@end

#define NSMenu TestMenu
#define NSMenuItem TestItem
#define NSApplication TestApp
#undef NSApp
#define NSApp app
#define main pianoCameraMain
#include "../PianoCameraApp.m"
#undef main

int main(void)
{
  @autoreleasepool {
    app = [TestApp new];
    const char *args[] = { "PianoCamera", "window" };
    CHECK(pianoCameraMain(2, args) == 0 && app.running && app.regular && app.delegate);
    CHECK(app.mainMenu.items.count);
    TestMenu *menu = app.mainMenu.items.firstObject.submenu;
    TestItem *quit = menu.items.lastObject;
    CHECK([quit.title isEqual:@"Quit Piano Camera"] && [quit.keyEquivalent isEqual:@"q"]);
    CHECK(quit.keyEquivalentModifierMask == NSEventModifierFlagCommand);
    CHECK(quit.target == app && quit.action == @selector(terminate:));
    [quit.target terminate:quit];
    CHECK(!app.running);
    puts("PASS native Quit menu wiring");
  }
  return 0;
}
