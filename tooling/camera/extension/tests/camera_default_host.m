// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Leo Zhang.
// Policy and selector-ABI checks only; never call a real preferred-camera writer.
#define PIANO_CAMERA_DEFAULT_HOST_TEST 1
#include "../camera-default.m"
#include <assert.h>

@interface WrongCameraABI : NSObject
+ (int)setUserPreferredCamera:(id)camera forClientPreferenceDomain:(id)domain;
@end
@implementation WrongCameraABI
+ (int)setUserPreferredCamera:(id)camera forClientPreferenceDomain:(id)domain { return 0; }
@end

static NSArray *history(NSString *uid)
{
  return @[@{@"CreatorID":@"fixture-provider", @"DeviceUID":uid, @"OverrideRanking":@2}];
}

static NSMutableDictionary *both(id value)
{
  NSMutableDictionary *map = [NSMutableDictionary new];
  for (NSString *domain in targetDomains()) if (value) map[historyKey(domain)] = value;
  return map;
}

int main(void)
{
  @autoreleasepool {
    NSObject *front = [NSObject new];
    __block NSMutableDictionary *map = both(nil);
    __block unsigned writes = 0, reads = 0;
    PianoHistoryReader read = ^id(NSString *key) { ++reads; return map[key]; };
    __block NSMutableDictionary *apps = [NSMutableDictionary new];
    PianoAppReader app = ^id(NSString *domain, NSString *key) { return apps[[domain stringByAppendingFormat:@"/%@", key]]; };
    NSString *qtChoice = [@"com.apple.QuickTimePlayerX/" stringByAppendingString:appChoiceKey(@"com.apple.QuickTimePlayerX")];
    PianoCameraSetter set = ^BOOL(id camera, NSString *domain) {
      assert(camera == front && [targetDomains() containsObject:domain]); ++writes;
      map[historyKey(domain)] = history(PIANO_FRONT_ID); return YES;
    };
    assert([historyKey(@"com.apple.PhotoBooth") isEqual:@"camera-history/com-apple-PhotoBooth/preferred-camera-history"]);
    assert([historyKey(@"com.apple.QuickTimePlayerX") isEqual:@"camera-history/com-apple-QuickTimePlayerX/preferred-camera-history"]);
    assert([historyKey(@"ryo.RecognizeMe") isEqual:@"camera-history/ryo-RecognizeMe/preferred-camera-history"]);
    const unsigned targets = (unsigned)targetDomains().count;
    assert(targets == 3 && [targetDomains() containsObject:@"ryo.RecognizeMe"]);

    // Automatic login work requires Aqua; explicit SSH actions require the
    // same non-root console UID and a proven GUI domain, not an Aqua manager.
    assert(sessionAllowed(YES, 501, 501, 0, YES, NO));
    assert(!sessionAllowed(YES, 501, 501, 501, NO, YES));
    assert(sessionAllowed(NO, 501, 501, 501, NO, YES));
    assert(!sessionAllowed(NO, 501, 501, 0, NO, YES));
    assert(!sessionAllowed(NO, 501, 501, 502, YES, YES));
    assert(!sessionAllowed(NO, 501, 501, 501, NO, NO));
    assert(!sessionAllowed(NO, 0, 0, 0, YES, YES));
    assert(!sessionAllowed(NO, 501, 0, 501, YES, YES));

    // No discovered front means no preference read or mutation.
    __block unsigned streams = 0;
    void (^streamed)(id) = ^(id camera) {
      assert(camera == front); ++streams;
      NSMutableArray *list = [history(PIANO_FRONT_ID) mutableCopy];
      if (map[streamedKey]) [list addObjectsFromArray:map[streamedKey]];
      map[streamedKey] = list;
    };
    assert(!applyTargets(nil, read, set) && !applyStreamed(nil, read, streamed) && reads == 0 && writes == 0 && streams == 0);

    // At login: the rear only streamed (v1.3.6 and older), nothing recorded, an empty or an unknown list: the front goes first.
    for (id before in @[history(PIANO_REAR_ID), NSNull.null, @[], @[@YES], @[@{@"DeviceUID":@1}]]) {
      map = both(nil); if (before != NSNull.null) map[streamedKey] = before;
      streams = 0;
      assert(applyStreamed(front, read, before == NSNull.null || [before count] ? streamed : ^(id camera) { map[streamedKey] = nil; streamed(camera); }));
      assert(streams == 1 && frontIsFirst(map[streamedKey]));
      assert(applyStreamed(front, read, streamed) && streams == 1);   // already first: nothing written
    }
    // A chosen camera is another record: no login step writes it, whatever it is.
    for (id chosen in @[history(PIANO_REAR_ID), history(PIANO_FRONT_ID), history(PIANO_PATTERN_ID), history(@"fixture-disconnected"), @"unknown"]) {
      map = both(chosen); map[streamedKey] = history(PIANO_REAR_ID);
      assert(applyStreamed(front, read, streamed) && writes == 0);
      for (NSString *domain in targetDomains()) assert([map[historyKey(domain)] isEqual:chosen]);
    }
    // A service that does not answer, or takes the call and does nothing, leaves no receipt: the next login tries again.
    map = both(nil);
    assert(!applyStreamed(front, read, ^(id camera) {}));
    map[streamedKey] = history(PIANO_REAR_ID);
    assert(!applyStreamed(front, read, ^(id camera) {}));

    // Only the explicit operation changes a chosen camera.
    map = both(nil);
    assert(applyTargets(front, read, set) && writes == targets && checkTargets(read, app));
    assert(applyTargets(front, read, set) && writes == targets);
    map = both(history(PIANO_FRONT_ID.lowercaseString));
    assert(applyTargets(front, read, set) && writes == targets && checkTargets(read, app));
    map = both(history(PIANO_REAR_ID)); map[historyKey(targetDomains()[1])] = history(PIANO_FRONT_ID);
    assert(applyTargets(front, read, set) && writes == 2 * targets - 1);
    // A failed/no-op framework call cannot count as a verified default.
    map = both(@[]);
    assert(!applyTargets(front, read, ^BOOL(id camera, NSString *domain) { return NO; }));
    assert(!applyTargets(front, read, ^BOOL(id camera, NSString *domain) { return YES; }));

    // --check reports what each app opens (verify-1 f1: QuickTime's own saved choice was the front, --check said not selected)
    assert([appChoiceKey(@"com.apple.QuickTimePlayerX") isEqual:@"MGDeviceRecordingDocumentViewControllerVideoDeviceSelectionUniqueID"]);
    assert(!appChoiceKey(@"com.apple.PhotoBooth") && !appChoiceKey(@"ryo.RecognizeMe"));
    map = both(nil); assert(checkTargets(read, app) && checkTargets(read, nil));   // nothing chosen or streamed: the built-in one, the front
    map = both(@[]); assert(checkTargets(read, app));
    map[streamedKey] = history(PIANO_REAR_ID); assert(!checkTargets(read, app));   // nothing chosen, the rear streamed last
    map[streamedKey] = history(PIANO_FRONT_ID); assert(checkTargets(read, app));
    map = both(history(PIANO_REAR_ID)); assert(!checkTargets(read, app));
    apps[qtChoice] = PIANO_FRONT_ID; assert(!checkTargets(read, app));             // Photo Booth still holds the rear
    map[historyKey(@"com.apple.PhotoBooth")] = history(PIANO_FRONT_ID); assert(!checkTargets(read, app));   // so does Face ID
    map[historyKey(@"ryo.RecognizeMe")] = history(PIANO_FRONT_ID); assert(checkTargets(read, app));
    apps[qtChoice] = PIANO_FRONT_ID.lowercaseString; assert(checkTargets(read, app));
    map = both(history(PIANO_FRONT_ID)); apps[qtChoice] = PIANO_REAR_ID; assert(!checkTargets(read, app));   // the app's choice wins
    apps[qtChoice] = @""; assert(checkTargets(read, app));
    apps[qtChoice] = @YES; assert(!checkTargets(read, app));
    [apps removeAllObjects];
    map = both(@YES); assert(!checkTargets(read, app));
    map = both(history(PIANO_PATTERN_ID)); assert(!checkTargets(read, app));

    SEL selection = NSSelectorFromString(@"setUserPreferredCamera:forClientPreferenceDomain:");
    assert(!methodMatches(Nil, selection, "v", 2));
    assert(!methodMatches(WrongCameraABI.class, selection, "v", 2));
    assert(!methodMatches(AVCaptureDevice.class, selection, "v", 1));
    // Genuine host framework metadata, inspected without invoking either private method.
    assert(methodMatches(AVCaptureDevice.class, selection, "v", 2));
    assert(methodMatches(NSClassFromString(@"AVCaptureProprietaryDefaultsSingleton"),
        NSSelectorFromString(@"objectForKey:"), "@", 1));
    assert(streamedMethodMatches(NSClassFromString(@"AVCaptureDALDevice")) && !streamedMethodMatches(NSObject.class));
    // One switch per account. An older build's receipt is no receipt for it; a malformed one is a bad receipt.
    assert(receiptSchemaValid(receiptValue()) && receiptValid(receiptValue()));
    id earlier = @{@"format":@1, @"frontUID":PIANO_FRONT_ID, @"targets":targetDomains()};   // v1.3.6
    assert(receiptSchemaValid(earlier) && !receiptValid(earlier));
    id malformed = @{@"format":@1, @"frontUID":PIANO_FRONT_ID, @"targets":@[@1]};
    assert(!receiptSchemaValid(malformed) && !receiptValid(malformed));
    assert(!receiptSchemaValid(@YES) && !receiptSchemaValid(@{@"format":@1}));
    puts("camera-default session/no-camera/streamed-once/chosen-untouched/explicit-selection/readback/app-choice-check/ABI/receipt PASS");
  }
}
