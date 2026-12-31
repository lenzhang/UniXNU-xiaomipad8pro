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
- (void)replyToApplicationShouldTerminate:(BOOL)answer;
@property(weak) id delegate;
@property(strong) TestMenu *mainMenu;
@property BOOL regular, running;
@property(getter=isActive) BOOL active;
@property unsigned activations;
@end
static TestApp *app;
@implementation TestApp
- (void)replyToApplicationShouldTerminate:(BOOL)answer { CHECK(answer); }
+ (instancetype)sharedApplication { return app; }
- (BOOL)setActivationPolicy:(NSApplicationActivationPolicy)policy
{
  return self.regular = (policy == NSApplicationActivationPolicyRegular);
}
- (void)run { self.running = YES; }
- (void)activate { ++_activations; self.active = YES; }
- (void)terminate:(id)sender
{
  [self.delegate applicationWillTerminate:[NSNotification notificationWithName:@"quit" object:self]];
  self.running = NO;
}
@end

@interface TestMains : NSObject
@property NSInteger selectedSegment;
@end
@implementation TestMains
+ (instancetype)segmentedControlWithLabels:(NSArray *)labels trackingMode:(NSInteger)mode target:(id)target action:(SEL)action
{
  CHECK(labels.count == 4 && mode == NSSegmentSwitchTrackingSelectOne && target && action == @selector(chooseMains:));
  return [self new];
}
@end
#define NSSegmentedControl TestMains

// Inert controls let the real launch delegate build its single window.
@interface TestView : NSObject
@property(strong) id font;
@property(copy) NSString *stringValue;
@property NSInteger orientation, alignment, bezelStyle;
@property CGFloat spacing;
@property NSEdgeInsets edgeInsets;
@property BOOL enabled;
@end
@implementation TestView
+ (instancetype)labelWithString:(NSString *)text { return [self new]; }
+ (instancetype)wrappingLabelWithString:(NSString *)text { return [self new]; }
+ (instancetype)boldSystemFontOfSize:(CGFloat)size { return [self new]; }
+ (instancetype)buttonWithTitle:(NSString *)title target:(id)target action:(SEL)action { return [self new]; }
+ (instancetype)stackViewWithViews:(NSArray *)views { return [self new]; }
@end

@interface TestWindow : NSObject
@property(copy) NSString *title;
@property(weak) id delegate;
@property(strong) id contentView, attachedSheet;
@property BOOL releasedWhenClosed, isVisible, isMiniaturized;
@property NSRect frame;
@property unsigned orders;
@end
@implementation TestWindow
- (instancetype)initWithContentRect:(NSRect)rect styleMask:(NSWindowStyleMask)style backing:(NSBackingStoreType)backing defer:(BOOL)defer
{
  if ((self = [super init])) _frame = rect;
  return self;
}
- (void)setContentSize:(NSSize)size {}
- (void)center {}
- (void)deminiaturize:(id)sender { CHECK(app.isActive); self.isMiniaturized = NO; }
- (void)makeKeyAndOrderFront:(id)sender { ++_orders; self.isVisible = YES; }
@end

@interface TestRequest : NSObject
@property(weak) id delegate;
@end
static unsigned submissions;
@implementation TestRequest
+ (instancetype)propertiesRequestForExtension:(NSString *)name queue:(dispatch_queue_t)queue { return [self new]; }
+ (instancetype)activationRequestForExtension:(NSString *)name queue:(dispatch_queue_t)queue { return [self new]; }
+ (instancetype)deactivationRequestForExtension:(NSString *)name queue:(dispatch_queue_t)queue { return [self new]; }
+ (instancetype)sharedManager { return [self new]; }
- (void)submitRequest:(TestRequest *)request
{
  CHECK(request.delegate);
  ++submissions;
  if (!app.running) [request.delegate request:(id)request foundProperties:@[]];
}
@end

// Keep even the handoff and the LaunchServices inputs local to the fixture.
static unsigned handoffs;
@interface TestWorkspace : NSObject
@end
@implementation TestWorkspace
+ (instancetype)sharedWorkspace { return [self new]; }
+ (instancetype)configuration { return [self new]; }
- (BOOL)openURL:(NSURL *)url { CHECK(NO); return NO; }
- (void)openApplicationAtURL:(NSURL *)url configuration:(id)configuration completionHandler:(id)completion
{
  CHECK([url.lastPathComponent isEqual:@"Photo Booth.app"] && !completion);
  ++handoffs;
  app.active = NO;
}
@end

@interface TestBundle : NSObject
@end
@implementation TestBundle
+ (instancetype)mainBundle { return [self new]; }
- (NSString *)bundleIdentifier { return @"com.unixnu.PianoCamera"; }
- (NSString *)bundlePath { return @"PianoCamera.app"; }
@end
static const char *launcher;
#define getuid() 1000u
#define setvbuf(stream, buffer, mode, size) ((void)0)
#define getenv(name) (!strcmp(name, "__CFBundleIdentifier") ? launcher : NULL)
#define NSBundle TestBundle
#define NSWorkspace TestWorkspace
#define NSWorkspaceOpenConfiguration TestWorkspace
#define NSWindow TestWindow
#define NSTextField TestView
#define NSButton TestView
#define NSFont TestView
#define NSStackView TestView
#define OSSystemExtensionRequest TestRequest
#define OSSystemExtensionManager TestRequest
#define NSMenu TestMenu
#define NSMenuItem TestItem
#define NSApplication TestApp
#undef NSApp
#define NSApp app
#include <assert.h>
#include "CameraPreferencesFixture.h"
#define main pianoCameraMain
#define PianoPreview TestPreview
#include "../PianoCameraApp.m"
#undef PianoPreview
#undef main

static unsigned previews;
@implementation TestPreview
- (instancetype)initWithWindow:(NSWindow *)window { CHECK(window); ++previews; return [super init]; }
- (void)stopWithCompletion:(dispatch_block_t)completion { completion(); }
@end

@interface TestExtension : NSObject
@property BOOL isEnabled, isAwaitingUserApproval, isUninstalling;
@end
@implementation TestExtension
- (NSString *)bundleShortVersion { return @"1.1"; }
- (NSString *)bundleVersion { return @"2"; }
@end

int main(void)
{
  @autoreleasepool {
    fixtureCountry = @"US";
    const char *setting[] = {"PianoCamera", "anti-banding", "60"};
    CHECK(pianoCameraMain(3, setting) == 0 && [fixtureOverride isEqual:@60]);
    setting[2] = "50";
    CHECK(pianoCameraMain(3, setting) == 0 && [fixtureOverride isEqual:@50]);
    setting[2] = "0";
    CHECK(pianoCameraMain(3, setting) == 0 && [fixtureOverride isEqual:@0]);
    setting[2] = "auto";
    CHECK(pianoCameraMain(3, setting) == 0 && !fixtureOverride);
    setting[2] = "50Hz";
    CHECK(pianoCameraMain(3, setting) == 2 && fixtureWrites == 4);
    fixtureWritable = NO;
    setting[2] = "50";
    CHECK(pianoCameraMain(3, setting) == 1 && !fixtureOverride && !app);
    puts("PASS app anti-banding setting, region reset and write failure");
    app = [TestApp new];
    const char *args[] = { "PianoCamera", "window" };
    CHECK(pianoCameraMain(2, args) == 0 && app.running && app.regular && app.delegate);
    CHECK(app.mainMenu.items.count);
    TestMenu *menu = app.mainMenu.items.firstObject.submenu;
    TestItem *quit = menu.items.lastObject;
    CHECK([quit.title isEqual:@"Quit Piano Camera"] && [quit.keyEquivalent isEqual:@"q"]);
    CHECK(quit.keyEquivalentModifierMask == NSEventModifierFlagCommand);
    CHECK(quit.target == app && quit.action == @selector(terminate:));
    puts("PASS native Quit menu wiring");

    Panel *panel = app.delegate;
    NSNotification *note = [NSNotification notificationWithName:@"fixture" object:app];
    [panel applicationDidFinishLaunching:note];
    CHECK(!panel.mains.selectedSegment);
    panel.mains.selectedSegment = 3;
    [panel chooseMains:panel.mains];
    CHECK(panel.mains.selectedSegment == 0 && !fixtureOverride);
    fixtureWritable = YES;
    for (NSInteger i = 3; i >= 0; --i) {
      panel.mains.selectedSegment = i;
      [panel chooseMains:panel.mains];
      CHECK((i ? [fixtureOverride isEqual:@[@0, @50, @60][i - 1]] : !fixtureOverride));
    }
    puts("PASS window selection and denied system preference write");
    TestWindow *window = panel.window;
    CHECK(window.delegate == panel && window.isVisible && submissions == 1);
    unsigned initial = window.orders, activations = app.activations;
    [panel openPhotoBooth:nil];
    CHECK(handoffs == 1 && !app.isActive);
    [panel request:(id)panel.request foundProperties:@[]];
    CHECK(panel.state.stringValue.length && window.orders == initial && !app.isActive);
    CHECK(!panel.request);
    app.active = YES;
    [panel applicationDidBecomeActive:note];
    CHECK(window.orders == initial + 1 && submissions == 2);
    [panel applicationDidBecomeActive:note];   // that read is still open: no second one
    CHECK(window.orders == initial + 2 && submissions == 2);
    initial = window.orders - 1;
    puts("PASS inactive completion and active return, which reads the state again");

    window.isMiniaturized = YES;
    window.isVisible = NO;
    [panel applicationDidBecomeActive:note];
    CHECK(window.isMiniaturized && window.orders == initial + 1);
    app.active = NO;
    CHECK(![panel applicationShouldHandleReopen:(id)app hasVisibleWindows:NO]);
    CHECK(window.isMiniaturized && window.orders == initial + 1 && !app.isActive);
    app.active = YES;
    [panel applicationDidBecomeActive:note];
    CHECK(!window.isMiniaturized && window.isVisible && window.orders == initial + 2);
    CHECK(![panel applicationShouldHandleReopen:(id)app hasVisibleWindows:YES]);
    CHECK(panel.window == window && window.orders == initial + 3 && submissions == 2);
    CHECK(app.activations == activations);
    puts("PASS minimize and repeated reopen reuse one window");

    window.attachedSheet = [NSObject new];
    [panel applicationDidBecomeActive:note];
    CHECK(window.orders == initial + 3);
    window.attachedSheet = nil;
    app.active = NO;
    [window.delegate windowDidEndSheet:note];
    CHECK(!app.isActive && window.orders == initial + 3);
    app.active = YES;
    [window.delegate windowDidEndSheet:note];
    CHECK(window.orders == initial + 4);
    puts("PASS sheet keeps focus until dismissed and app active");

    TestRequest *old = panel.request;
    [panel activateExtension:nil];
    TestRequest *pending = panel.request;
    NSString *status = panel.state.stringValue;
    CHECK(submissions == 3 && pending.delegate == panel && !panel.activate.enabled);
    [panel request:(id)old foundProperties:@[]];
    CHECK([panel.state.stringValue isEqual:status] && !panel.activate.enabled);
    [panel applicationDidBecomeActive:note];   // back from Settings: the approval's own answer is still to come
    CHECK(submissions == 3 && panel.request == pending && window.orders == initial + 5);
    [quit.target terminate:quit];
    CHECK(!app.running && !pending.delegate && !panel.request);
    [panel request:(id)pending didFinishWithResult:OSSystemExtensionRequestCompleted];
    [panel requestNeedsUserApproval:(id)pending];
    [panel request:(id)pending didFailWithError:[NSError errorWithDomain:@"fixture" code:1 userInfo:nil]];
    [panel request:(id)pending foundProperties:@[]];
    [panel applicationDidBecomeActive:note];
    CHECK([panel.state.stringValue isEqual:status] && submissions == 3 && window.orders == initial + 5);
    puts("PASS Quit with activation pending ignores late callbacks");

    launcher = "com.unixnu.PianoCamera";
    const char *opened[] = { "PianoCamera" };
    CHECK(pianoCameraMain(1, opened) == 0 && app.running);
    panel = app.delegate;
    [panel applicationDidFinishLaunching:note];
    TestWindow *second = panel.window;
    CHECK(second != window && second.delegate == panel);
    pending = panel.request;
    [second.delegate windowWillClose:[NSNotification notificationWithName:@"close" object:second]];
    CHECK([panel applicationShouldTerminateAfterLastWindowClosed:(id)app]);
    unsigned orders = second.orders;
    [panel applicationDidBecomeActive:note];
    CHECK(second.orders == orders && !panel.window);
    [app terminate:nil];
    CHECK(!pending.delegate && !app.running);
    puts("PASS app launch, close during initial read and last-window termination");

    // The extension is off when the app opens and is switched on in Settings: the camera comes on the return, not on the next launch.
    CHECK(pianoCameraMain(1, opened) == 0 && app.running);
    panel = app.delegate;
    [panel applicationDidFinishLaunching:note];
    TestExtension *extension = [TestExtension new];
    [panel request:(id)panel.request foundProperties:(id)@[extension]];
    CHECK(!previews && !panel.preview);
    extension.isEnabled = YES;
    [panel applicationDidBecomeActive:note];
    CHECK(panel.request);
    [panel request:(id)panel.request foundProperties:(id)@[extension]];
    CHECK(previews == 1 && panel.preview);
    [panel applicationDidBecomeActive:note];
    CHECK(!panel.request && previews == 1);
    // A failed request leaves nothing open either.
    panel.preview = nil;
    [panel applicationDidBecomeActive:note];
    [panel request:(id)panel.request didFailWithError:[NSError errorWithDomain:@"fixture" code:1 userInfo:nil]];
    CHECK(!panel.request);
    [app terminate:nil];
    puts("PASS extension switched on in Settings: camera and switch on return");

    app = [TestApp new];
    unsigned before = submissions;
    const char *properties[] = { "PianoCamera", "properties" };
    CHECK(pianoCameraMain(2, properties) == 0);
    launcher = "com.apple.Terminal";
    CHECK(pianoCameraMain(1, opened) == 0);
    launcher = NULL;
    CHECK(pianoCameraMain(1, opened) == 0);
    CHECK(submissions == before + 3 && !app.running && !app.mainMenu && !app.delegate);
    puts("PASS explicit properties and shell defaults stay headless");
  }
  return 0;
}
