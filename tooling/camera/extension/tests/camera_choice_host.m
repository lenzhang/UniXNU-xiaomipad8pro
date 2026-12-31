// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Leo Zhang.
// This Mac's own AVFoundation decides between two stand-in cameras. Its preference service is replaced by a dictionary before the
// first question, so nothing is read from or written to the user's preferences, and no camera is started.
#define PIANO_CAMERA_DEFAULT_HOST_TEST 1
#include "../camera-default.m"
#include "../PianoPreview.m"
#include <assert.h>

static NSMutableDictionary *store;
static NSMutableDictionary *observers;
static NSArray *cameras;

// AVFoundation's own device class with our two identifiers and none of its set-up. They live until exit; their dealloc never runs.
static id camera(NSString *name, uint32_t transport)
{
  Class dal = NSClassFromString(@"AVCaptureDALDevice");
  Class type = objc_allocateClassPair(dal, [@"StandIn" stringByAppendingString:[name substringFromIndex:32]].UTF8String, 0);
  assert(type);
  NSDictionary *answers = @{
    @"hasMediaType:":^BOOL(id s, id media) { return [media isEqual:AVMediaTypeVideo]; },
    @"deviceType":^id(id s) { return AVCaptureDeviceTypeBuiltInWideAngleCamera; },
    @"isSuspended":^BOOL(id s) { return NO; },
    @"transportType":^uint32_t(id s) { return transport; },
    @"description":^id(id s) { return name; }
  };
  for (NSString *selector in answers) {
    Method method = class_getInstanceMethod(dal, NSSelectorFromString(selector));
    assert(method);
    class_addMethod(type, method_getName(method), imp_implementationWithBlock(answers[selector]), method_getTypeEncoding(method));
  }
  objc_registerClassPair(type);
  id device = class_createInstance(type, 0);
  (void)CFBridgingRetain(device);
  const char *ivars[] = {"_uniqueID", "_creatorID"};
  NSString *values[] = {name, @"fixture"};
  for (unsigned i = 0; i < 2; ++i) {
    Ivar ivar = class_getInstanceVariable(dal, ivars[i]);
    assert(ivar);
    (void)CFBridgingRetain(values[i]); object_setIvar(device, ivar, values[i]);
  }
  return device;
}

static void replace(Class type, const char *selector, id block)
{
  Method method = class_getClassMethod(type, sel_registerName(selector));
  assert(method); method_setImplementation(method, imp_implementationWithBlock(block));
}

static void put(NSString *key, id value)
{
  store[key] = value;
  void (^changed)(NSString *, id) = observers[key];
  if (changed) changed(key, value);
}

// Piano Camera's Front / Rear menu, without a window.
@interface Menu : NSObject
@property NSInteger indexOfSelectedItem;
@end
@implementation Menu
- (void)selectItemAtIndex:(NSInteger)index { self.indexOfSelectedItem = index; }
@end
@interface Label : NSObject
@property(copy) NSString *stringValue;
@end
@implementation Label
@end

static NSArray *entry(id device)   // as AVFoundation records it
{
  return @[((id (*)(id, SEL))objc_msgSend)(device, NSSelectorFromString(@"_cameraInfo"))];
}

int main(void)
{
  @autoreleasepool {
    store = [NSMutableDictionary new]; observers = [NSMutableDictionary new];
    Class defaults = NSClassFromString(@"AVCaptureProprietaryDefaultsSingleton"), dal = NSClassFromString(@"AVCaptureDALDevice");
    // Private names, read from 27.2.1 and 27.3. Another macOS may lack them: say so, the policy tests still ran.
    for (NSString *name in @[@"objectForKey:", @"proprietaryDefaultsDomainForClient", @"camerasIneligibleToParticpateInOverridingList",
        @"cameraHistoryDownplayOverrideList", @"addObserver:forKey:callHandlerForInitialValue:defaultChangedHandler:",
        @"updateCameraHistory:withCameraInfo:maxLength:updateCameraHistoryDownplayOverrideList:cameraCanBeInOverrideList:"])
      if (!class_getClassMethod(defaults, NSSelectorFromString(name))) {
        printf("camera-choice SKIPPED: this macOS has no %s\n", name.UTF8String); return 0;
      }
    __block NSUInteger longest = 0;
    replace(defaults, "objectForKey:", ^id(id s, NSString *key) { return store[key]; });
    replace(defaults, "proprietaryDefaultsDomainForClient", ^id(id s) { return @"com.apple.PhotoBooth"; });
    replace(defaults, "camerasIneligibleToParticpateInOverridingList", ^id(id s) { return @[]; });
    replace(defaults, "cameraHistoryDownplayOverrideList", ^id(id s) { return @[]; });
    replace(defaults, "addObserver:forKey:callHandlerForInitialValue:defaultChangedHandler:",
            ^(id s, id observer, NSString *key, BOOL initial, void (^changed)(NSString *, id)) {
      observers[key] = [changed copy]; if (initial) changed(key, store[key]);
    });
    replace(defaults, "updateCameraHistory:withCameraInfo:maxLength:updateCameraHistoryDownplayOverrideList:cameraCanBeInOverrideList:",
            ^(id s, NSString *key, NSDictionary *info, NSUInteger most, BOOL downplay, BOOL eligible) {
      assert(key && info); longest = most;
      NSMutableArray *list = [store[key] ?: @[] mutableCopy]; [list removeObject:info]; [list insertObject:info atIndex:0]; put(key, list);
    });
    id front = camera(PIANO_FRONT_ID, 'bltn'), rear = camera(PIANO_REAR_ID, 'pci ');
    cameras = @[rear, front];
    replace(dal, "devices", ^id(id s) { return cameras; });
    id (*ask)(id, SEL, id) = (void *)objc_msgSend;
    // QuickTime asks for the default device; Photo Booth, FaceTime and Safari for the preferred one. Both must agree.
    id (^opens)(void) = ^id {
      id device = ask(dal, @selector(defaultDeviceWithMediaType:), AVMediaTypeVideo);
      ((void (*)(id, SEL, BOOL))objc_msgSend)(dal, NSSelectorFromString(@"_refreshPreferredCameraProperties:"), NO);
      assert(((id (*)(id, SEL))objc_msgSend)(dal, @selector(systemPreferredCamera)) == device);
      assert(((id (*)(id, SEL))objc_msgSend)(dal, @selector(userPreferredCamera)) == device);
      return device;
    };

    // Nothing recorded: the built-in one. Then v1.3.6's accident: the rear streamed once, chosen by nobody, and it leads.
    assert(opens() == front);
    assert(observers[streamedKey] && observers[historyKey(@"com.apple.PhotoBooth")]);   // the two records, by their real keys
    put(streamedKey, entry(rear)); assert(opens() == rear);

    PianoHistoryReader read = ^id(NSString *key) { return store[key]; };
    void (^streamed)(id) = ^(id device) {   // AVFoundation's own method, as main() calls it
      ((void (*)(id, SEL))objc_msgSend)(device, NSSelectorFromString(@"updateStreamingDeviceHistory"));
    };
    assert(applyStreamed(front, read, streamed) && longest == 10 && [store[streamedKey] count] == 2);
    assert(opens() == front);
    assert(!store[historyKey(@"com.apple.PhotoBooth")]);   // the switch is not a choice

    // The rear chosen before the switch, or after it, is what the app opens.
    put(streamedKey, entry(rear)); put(historyKey(@"com.apple.PhotoBooth"), entry(rear));
    assert(applyStreamed(front, read, streamed) && opens() == rear);
    put(historyKey(@"com.apple.PhotoBooth"), entry(front)); assert(opens() == front);
    put(historyKey(@"com.apple.PhotoBooth"), entry(rear)); assert(opens() == rear);
    puts("camera-choice AVFoundation built-in/streamed/switch/chosen-before/chosen-after PASS");

    // Piano Camera (PianoPreview.m) opens with the present default and takes the user's choice after that. AVFoundation is asked for
    // the camera and answers none, so nothing starts.
    [store removeAllObjects];
    for (NSString *key in observers) ((void (^)(NSString *, id))observers[key])(key, nil);
    __block NSString *asked = nil;
    replace(AVCaptureDevice.class, "deviceWithUniqueID:", ^id(id s, NSString *identifier) { asked = identifier; return nil; });
    __block void (^answer)(BOOL) = nil;   // the user's, to the camera prompt
    replace(AVCaptureDevice.class, "requestAccessForMediaType:completionHandler:", ^(id s, id media, void (^done)(BOOL)) { answer = [done copy]; });
    PianoPreview *preview = [PianoPreview alloc];
    dispatch_queue_t queue = dispatch_queue_create("preview", DISPATCH_QUEUE_SERIAL);
    Menu *menu = [Menu new];
    Label *label = [Label new]; [preview setValue:label forKey:@"_status"];
    [preview setValue:queue forKey:@"_queue"]; [preview setValue:[PianoPreviewFrames new] forKey:@"_frames"];
    [preview setValue:menu forKey:@"_sensor"];
    void (^settle)(void) = ^{
      for (unsigned i = 0; i < 2; ++i) {
        dispatch_sync(queue, ^{});
        __block BOOL drained = NO; dispatch_async(dispatch_get_main_queue(), ^{ drained = YES; });
        while (!drained) [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
      }
    };
    NSString *(^shows)(id) = ^NSString *(id sender) {
      asked = nil; [preview switchCamera:sender]; settle(); assert(!asked);   // nothing starts before the answer
      answer(YES); settle(); return asked;
    };
    assert([shows(nil) isEqual:PIANO_FRONT_ID] && menu.indexOfSelectedItem == 0);   // never chosen: the front
    menu.indexOfSelectedItem = 1; assert([shows(menu) isEqual:PIANO_REAR_ID]);
    streamed(rear); assert(opens() == rear);   // what the running session records: the default of every app without a choice
    menu.indexOfSelectedItem = 0; assert([shows(nil) isEqual:PIANO_REAR_ID] && menu.indexOfSelectedItem == 1);   // the next launch
    menu.indexOfSelectedItem = 0; assert([shows(menu) isEqual:PIANO_FRONT_ID]);
    streamed(front); assert(opens() == front && [shows(nil) isEqual:PIANO_FRONT_ID] && menu.indexOfSelectedItem == 0);
    asked = nil; [preview switchCamera:menu]; answer(NO); settle();
    assert(!asked && [label.stringValue containsString:@"Settings"]);   // refused: no camera runs, and the window says why
    [preview switchCamera:menu]; [preview stopWithCompletion:nil]; answer(YES); settle();
    assert(!asked);   // Quit with the prompt open: a late yes starts nothing
    puts("camera-choice PianoCamera never-chosen/rear/next-launch/front/refused/quit PASS");
  }
}
