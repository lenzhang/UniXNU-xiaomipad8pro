// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
//
// In-session Aqua static wallpaper synchronizer (unit piano-still-wallpaper, task com.unixnu.piano-wallpaper-sync).
// On macOS 27.3, pre-login seeding of Store/Index.plist alone is insufficient if WallpaperAgent has not registered
// active NSScreen display UUIDs, if StoreIndexMigrationVersion < 10 in cfprefsd triggers first-run Sonoma migration,
// or if Idle / SystemDefault / Displays entries fall back to Golden Gate Aerial video (4207734D-74FE-4F92-B5E1-6EC8DEE24A15.mov)
// on screen-off -> wake or cover close -> open.
//
// Policy:
//  1. On first v1.1.0 Aqua login (before .piano-static-v110 exists), unless the user already selected a custom non-default
//     wallpaper, register DefaultAerial.jpg on all active screens via NSWorkspace, set StoreIndexMigrationVersion=10 and
//     SonomaFirstRunMigrationPerformed=YES, pin AllSpacesAndDisplays + Idle + SystemDefault + Displays + Spaces in Index.plist
//     to the linked static image choice, unlink pre-cached aerials/videos/*.mov, restart the current user's WallpaperAgent and
//     WallpaperAerialsExtension by exact PID (proc_listpids + proc_pidpath, never killall/pkill), and write .piano-static-v110.
//  2. Once stamped, any wallpaper manually selected later by the user in System Settings (including an Aerial) is untouched.
//     If AllSpacesAndDisplays is still our default static image and a newly attached display or Idle/SystemDefault entry
//     drifted to Provider 'default' / Aerial, heal only those scopes back to the static image.
//  3. Host tests pass PIANO_WALLPAPER_SYNC_TEST_HOME so no host NSWorkspace, CFPreferences, or host processes are touched.

#import <AppKit/AppKit.h>
#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#include <libproc.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef NS_ENUM(NSInteger, PianoChoiceKind) {
  PianoChoiceMissing = 0,
  PianoChoiceOurCurrentStatic,
  PianoChoiceLegacyStatic,
  PianoChoiceDynamicOrDefault,
  PianoChoiceCustomUser,
};

static NSData *binaryPlist(id obj) {
  NSError *err = nil;
  return [NSPropertyListSerialization dataWithPropertyList:obj
                                                    format:NSPropertyListBinaryFormat_v1_0
                                                   options:0
                                                     error:&err];
}

static id loadPlistFile(NSString *path) {
  NSData *data = [NSData dataWithContentsOfFile:path];
  if (!data.length) return nil;
  NSError *err = nil;
  return [NSPropertyListSerialization propertyListWithData:data
                                                   options:NSPropertyListMutableContainersAndLeaves
                                                    format:NULL
                                                     error:&err];
}

static BOOL writeBinaryPlistAtomic(NSDictionary *dict, NSString *path, mode_t mode) {
  NSString *dir = [path stringByDeletingLastPathComponent];
  NSError *err = nil;
  if (![[NSFileManager defaultManager] createDirectoryAtPath:dir
                                 withIntermediateDirectories:YES
                                                  attributes:nil
                                                       error:&err]) {
    return NO;
  }
  NSData *data = binaryPlist(dict);
  if (!data.length) return NO;
  if (![data writeToFile:path options:NSDataWritingAtomic error:&err]) return NO;
  chmod(path.fileSystemRepresentation, mode);
  return YES;
}

static NSURL *resolveStockWallpaperURL(NSString *testStock) {
  if (testStock.length) {
    if ([[NSFileManager defaultManager] isReadableFileAtPath:testStock]) {
      return [NSURL fileURLWithPath:testStock isDirectory:NO];
    }
    return nil;
  }
  NSArray<NSString *> *candidates = @[
    @"/System/Library/Wallpapers/.default/DefaultAerial.jpg",
    @"/System/Library/Wallpapers/.default/DefaultAerial.heic",
    @"/usr/local/share/piano/wallpaper/still.png",
    @"/private/var/piano/wallpaper/still.png",
  ];
  for (NSString *candidate in candidates) {
    if ([[NSFileManager defaultManager] isReadableFileAtPath:candidate]) {
      return [NSURL fileURLWithPath:candidate isDirectory:NO];
    }
  }
  return nil;
}

static NSString *extractChoiceURLString(NSDictionary *choice) {
  id files = choice[@"Files"];
  if ([files isKindOfClass:[NSArray class]] && [(NSArray *)files count] > 0) {
    id first = ((NSArray *)files)[0];
    if ([first isKindOfClass:[NSDictionary class]]) {
      id rel = ((NSDictionary *)first)[@"relative"];
      if ([rel isKindOfClass:[NSString class]] && [(NSString *)rel length] > 0) {
        return rel;
      }
    }
  }
  id cfg = choice[@"Configuration"];
  NSDictionary *cfgDict = nil;
  if ([cfg isKindOfClass:[NSDictionary class]]) {
    cfgDict = cfg;
  } else if ([cfg isKindOfClass:[NSData class]] && [(NSData *)cfg length] > 0) {
    id parsed = [NSPropertyListSerialization propertyListWithData:cfg options:0 format:NULL error:NULL];
    if ([parsed isKindOfClass:[NSDictionary class]]) cfgDict = parsed;
  }
  if (cfgDict) {
    id urlObj = cfgDict[@"url"];
    if ([urlObj isKindOfClass:[NSDictionary class]] && [urlObj[@"relative"] isKindOfClass:[NSString class]]) {
      return urlObj[@"relative"];
    }
    if ([urlObj isKindOfClass:[NSString class]]) return urlObj;
  }
  return nil;
}

static PianoChoiceKind classifyChoice(NSDictionary *choice, NSString *stockURLString) {
  if (![choice isKindOfClass:[NSDictionary class]]) return PianoChoiceMissing;
  NSString *provider = [choice[@"Provider"] isKindOfClass:[NSString class]] ? choice[@"Provider"] : @"";
  if (!provider.length) return PianoChoiceMissing;
  if ([provider isEqualToString:@"default"] ||
      [provider rangeOfString:@"WallpaperAerials" options:NSCaseInsensitiveSearch].location != NSNotFound ||
      [provider rangeOfString:@".aerials" options:NSCaseInsensitiveSearch].location != NSNotFound ||
      [provider hasSuffix:@".sequoia"] || [provider hasSuffix:@".tahoe"] ||
      [provider hasSuffix:@".sonoma"] || [provider hasSuffix:@".dynamic"] ||
      [provider hasSuffix:@".macintosh"]) {
    return PianoChoiceDynamicOrDefault;
  }
  if ([provider isEqualToString:@"com.apple.wallpaper.choice.image"]) {
    NSString *url = extractChoiceURLString(choice) ?: @"";
    if (stockURLString.length && [url isEqualToString:stockURLString]) {
      return PianoChoiceOurCurrentStatic;
    }
    if ([url hasSuffix:@"/DefaultAerial.jpg"]) {
      return PianoChoiceOurCurrentStatic;
    }
    if ([url hasSuffix:@"/DefaultDesktop.heic"] ||
        [url hasSuffix:@"/DefaultAerial.heic"] ||
        [url hasSuffix:@"/Sonoma.heic"] ||
        [url hasSuffix:@"/piano/wallpaper/still.png"] ||
        [url rangeOfString:@"UniXNU" options:NSCaseInsensitiveSearch].location != NSNotFound) {
      return PianoChoiceLegacyStatic;
    }
    return url.length ? PianoChoiceCustomUser : PianoChoiceMissing;
  }
  return PianoChoiceCustomUser;
}

static BOOL inspectScopeNode(NSDictionary *scopeNode, NSString *stockURLString,
                             BOOL *sawCurrentStatic, BOOL *sawLegacyOrDynamic, BOOL *sawCustomUser) {
  if (![scopeNode isKindOfClass:[NSDictionary class]]) return NO;
  NSString *type = [scopeNode[@"Type"] isKindOfClass:[NSString class]] ? scopeNode[@"Type"] : @"";
  NSMutableArray<NSDictionary *> *subNodes = [NSMutableArray array];
  if ([type isEqualToString:@"linked"] && [scopeNode[@"Linked"] isKindOfClass:[NSDictionary class]]) {
    [subNodes addObject:scopeNode[@"Linked"]];
  } else {
    if ([scopeNode[@"Desktop"] isKindOfClass:[NSDictionary class]]) [subNodes addObject:scopeNode[@"Desktop"]];
    if ([scopeNode[@"Idle"] isKindOfClass:[NSDictionary class]]) [subNodes addObject:scopeNode[@"Idle"]];
    if (!subNodes.count && [scopeNode[@"Linked"] isKindOfClass:[NSDictionary class]]) {
      [subNodes addObject:scopeNode[@"Linked"]];
    }
  }
  if (!subNodes.count) return NO;
  BOOL sawAny = NO;
  for (NSDictionary *sub in subNodes) {
    NSDictionary *content = [sub[@"Content"] isKindOfClass:[NSDictionary class]] ? sub[@"Content"] : nil;
    NSArray *choices = [content[@"Choices"] isKindOfClass:[NSArray class]] ? content[@"Choices"] : nil;
    if (!choices.count) return NO;
    for (id ch in choices) {
      PianoChoiceKind kind = classifyChoice(ch, stockURLString);
      if (kind == PianoChoiceMissing) return NO;
      sawAny = YES;
      if (kind == PianoChoiceOurCurrentStatic) *sawCurrentStatic = YES;
      else if (kind == PianoChoiceLegacyStatic || kind == PianoChoiceDynamicOrDefault) *sawLegacyOrDynamic = YES;
      else if (kind == PianoChoiceCustomUser) *sawCustomUser = YES;
    }
  }
  return sawAny;
}

static BOOL scopeIsCleanCurrentStatic(NSDictionary *scopeNode, NSString *stockURLString) {
  if (![scopeNode isKindOfClass:[NSDictionary class]]) return NO;
  if (![scopeNode[@"Type"] isEqualToString:@"linked"]) return NO;
  BOOL cur = NO, bad = NO, custom = NO;
  if (!inspectScopeNode(scopeNode, stockURLString, &cur, &bad, &custom)) return NO;
  return cur && !bad && !custom;
}

static NSDictionary *makeStaticLinkedNode(NSString *stockURLString) {
  NSData *cfg = binaryPlist(@{
    @"type": @"imageFile",
    @"url": @{@"relative": stockURLString},
  });
  NSDictionary *choice = @{
    @"Configuration": cfg ?: [NSData data],
    @"Files": @[@{@"relative": stockURLString}],
    @"Provider": @"com.apple.wallpaper.choice.image",
  };
  NSDate *now = [NSDate dateWithTimeIntervalSince1970:1794441600.0]; // 2026-11-12T00:00:00Z deterministic fallback
  return @{
    @"Linked": @{
      @"Content": @{
        @"Choices": @[choice],
        @"EncodedOptionValues": @"$null",
        @"Shuffle": @"$null",
      },
      @"LastSet": now,
      @"LastUse": now,
    },
    @"Type": @"linked",
  };
}

static void syncWallpaperPreferences(NSString *home, BOOL isTest) {
  NSArray<NSString *> *prefPaths = @[
    [home stringByAppendingPathComponent:@"Library/Preferences/com.apple.wallpaper.plist"],
    [home stringByAppendingPathComponent:
      @"Library/Containers/com.apple.wallpaper.agent/Data/Library/Preferences/com.apple.wallpaper.plist"],
  ];
  for (NSUInteger idx = 0; idx < prefPaths.count; idx++) {
    NSString *prefPath = prefPaths[idx];
    if (idx == 1) {
      NSString *containerLib = [home stringByAppendingPathComponent:
        @"Library/Containers/com.apple.wallpaper.agent/Data/Library"];
      BOOL isDir = NO;
      if (![[NSFileManager defaultManager] fileExistsAtPath:containerLib isDirectory:&isDir] || !isDir) {
        continue;
      }
    }
    id existing = loadPlistFile(prefPath);
    NSMutableDictionary *dict = [existing isKindOfClass:[NSDictionary class]]
        ? [(NSDictionary *)existing mutableCopy]
        : [NSMutableDictionary dictionary];
    NSNumber *ver = [dict[@"StoreIndexMigrationVersion"] isKindOfClass:[NSNumber class]]
        ? dict[@"StoreIndexMigrationVersion"] : @0;
    NSNumber *done = [dict[@"SonomaFirstRunMigrationPerformed"] isKindOfClass:[NSNumber class]]
        ? dict[@"SonomaFirstRunMigrationPerformed"] : @NO;
    if (ver.integerValue < 10 || !done.boolValue) {
      dict[@"StoreIndexMigrationVersion"] = @10;
      dict[@"SonomaFirstRunMigrationPerformed"] = @YES;
      writeBinaryPlistAtomic(dict, prefPath, 0600);
    }
  }
  if (!isTest) {
    CFStringRef domain = CFSTR("com.apple.wallpaper");
    int ten = 10;
    CFNumberRef tenNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &ten);
    if (tenNum) {
      CFPreferencesSetAppValue(CFSTR("StoreIndexMigrationVersion"), tenNum, domain);
      CFRelease(tenNum);
    }
    CFPreferencesSetAppValue(CFSTR("SonomaFirstRunMigrationPerformed"), kCFBooleanTrue, domain);
    CFPreferencesAppSynchronize(domain);
  }
}

static NSUInteger removeCachedAerialVideos(NSString *home) {
  NSArray<NSString *> *dirs = @[
    [home stringByAppendingPathComponent:@"Library/Application Support/com.apple.wallpaper/aerials/videos"],
    [home stringByAppendingPathComponent:
      @"Library/Containers/com.apple.wallpaper.agent/Data/Library/Application Support/com.apple.wallpaper/aerials/videos"],
  ];
  NSFileManager *fm = [NSFileManager defaultManager];
  NSUInteger removed = 0;
  for (NSString *dir in dirs) {
    NSArray<NSString *> *names = [fm contentsOfDirectoryAtPath:dir error:NULL];
    for (NSString *name in names) {
      if (![[name.pathExtension lowercaseString] isEqualToString:@"mov"]) continue;
      NSString *full = [dir stringByAppendingPathComponent:name];
      struct stat st;
      if (lstat(full.fileSystemRepresentation, &st) == 0 && S_ISREG(st.st_mode)) {
        if (unlink(full.fileSystemRepresentation) == 0) removed++;
      }
    }
  }
  return removed;
}

static NSUInteger restartUserWallpaperDaemonsByExactPID(BOOL isTest, NSString *testLogPath) {
  if (isTest) {
    if (testLogPath.length) {
      NSString *line = @"restart-exact-pid: WallpaperAgent WallpaperAerialsExtension\n";
      NSFileHandle *fh = [NSFileHandle fileHandleForWritingAtPath:testLogPath];
      if (fh) {
        [fh seekToEndOfFile];
        [fh writeData:[line dataUsingEncoding:NSUTF8StringEncoding]];
        [fh closeFile];
      } else {
        [line writeToFile:testLogPath atomically:YES encoding:NSUTF8StringEncoding error:NULL];
      }
    }
    return 0;
  }
  uid_t uid = getuid();
  pid_t selfPid = getpid();
  int bytes = proc_listpids(PROC_UID_ONLY, uid, NULL, 0);
  if (bytes <= 0) return 0;
  size_t cap = (size_t)bytes + 64 * sizeof(pid_t);
  pid_t *pids = (pid_t *)calloc(1, cap);
  if (!pids) return 0;
  int actual = proc_listpids(PROC_UID_ONLY, uid, pids, (int)cap);
  NSUInteger count = 0;
  if (actual > 0) {
    int n = actual / (int)sizeof(pid_t);
    for (int i = 0; i < n; i++) {
      pid_t pid = pids[i];
      if (pid <= 1 || pid == selfPid) continue;
      char pathbuf[PROC_PIDPATHINFO_MAXSIZE];
      memset(pathbuf, 0, sizeof(pathbuf));
      if (proc_pidpath(pid, pathbuf, sizeof(pathbuf)) <= 0) continue;
      NSString *execPath = [NSString stringWithUTF8String:pathbuf];
      NSString *name = execPath.lastPathComponent;
      if ([name isEqualToString:@"WallpaperAgent"] ||
          [name isEqualToString:@"WallpaperAerialsExtension"]) {
        if (kill(pid, SIGTERM) == 0) count++;
      }
    }
  }
  free(pids);
  return count;
}

static void registerDesktopImageWithWorkspace(NSURL *stockURL, BOOL isTest,
                                              NSString *indexPath, NSString *testDisplayUUID,
                                              NSString *testLogPath) {
  if (isTest) {
    if (testLogPath.length) {
      NSString *line = [NSString stringWithFormat:@"nsworkspace-set:%@\n", stockURL.absoluteString];
      [line writeToFile:testLogPath atomically:YES encoding:NSUTF8StringEncoding error:NULL];
    }
    if (testDisplayUUID.length) {
      id cur = loadPlistFile(indexPath);
      NSMutableDictionary *dict = [cur isKindOfClass:[NSDictionary class]]
          ? [(NSDictionary *)cur mutableCopy]
          : [NSMutableDictionary dictionary];
      NSDictionary *node = makeStaticLinkedNode(stockURL.absoluteString);
      dict[@"AllSpacesAndDisplays"] = node;
      NSMutableDictionary *displays = [dict[@"Displays"] isKindOfClass:[NSDictionary class]]
          ? [(NSDictionary *)dict[@"Displays"] mutableCopy]
          : [NSMutableDictionary dictionary];
      displays[testDisplayUUID] = @{
        @"Linked": @{
          @"Content": @{
            @"Choices": @[@{@"Configuration": [NSData data], @"Files": @[], @"Provider": @"default"}],
            @"EncodedOptionValues": @"$null",
            @"Shuffle": @"$null",
          },
          @"LastSet": [NSDate dateWithTimeIntervalSince1970:1794441600.0],
          @"LastUse": [NSDate dateWithTimeIntervalSince1970:1794441600.0],
        },
        @"Type": @"linked",
      };
      dict[@"Displays"] = displays;
      writeBinaryPlistAtomic(dict, indexPath, 0644);
    }
    return;
  }
  NSArray<NSScreen *> *screens = [NSScreen screens];
  for (int attempt = 0; attempt < 40 && screens.count == 0; attempt++) {
    usleep(250000);
    screens = [NSScreen screens];
  }
  for (NSScreen *screen in screens) {
    NSError *err = nil;
    [[NSWorkspace sharedWorkspace] setDesktopImageURL:stockURL forScreen:screen options:@{} error:&err];
  }
  if (screens.count > 0) {
    usleep(300000);
  }
}

static NSDictionary *normalizeStaticStore(NSDictionary *existing, NSString *stockURLString, BOOL *outChanged) {
  NSMutableDictionary *store = [existing isKindOfClass:[NSDictionary class]]
      ? [existing mutableCopy]
      : [NSMutableDictionary dictionary];
  NSDictionary *staticLinked = nil;
  if (scopeIsCleanCurrentStatic(store[@"AllSpacesAndDisplays"], stockURLString)) {
    staticLinked = [store[@"AllSpacesAndDisplays"] copy];
  } else {
    staticLinked = makeStaticLinkedNode(stockURLString);
  }
  BOOL changed = NO;
  for (NSString *topKey in @[@"AllSpacesAndDisplays", @"Idle", @"SystemDefault"]) {
    if (!scopeIsCleanCurrentStatic(store[topKey], stockURLString)) {
      store[topKey] = staticLinked;
      changed = YES;
    }
  }
  for (NSString *mapKey in @[@"Displays", @"Spaces"]) {
    if (![store[mapKey] isKindOfClass:[NSDictionary class]]) {
      store[mapKey] = @{};
      changed = YES;
      continue;
    }
    NSDictionary *oldMap = store[mapKey];
    NSMutableDictionary *newMap = [NSMutableDictionary dictionaryWithCapacity:oldMap.count];
    BOOL mapChanged = NO;
    for (id key in oldMap) {
      id val = oldMap[key];
      if ([val isKindOfClass:[NSDictionary class]] && scopeIsCleanCurrentStatic(val, stockURLString)) {
        newMap[key] = val;
      } else {
        newMap[key] = staticLinked;
        mapChanged = YES;
      }
    }
    if (mapChanged) {
      store[mapKey] = newMap;
      changed = YES;
    }
  }
  if (outChanged) *outChanged = changed;
  return store;
}

static BOOL storeIsPureCustomUserChoice(NSDictionary *store, NSString *stockURLString) {
  if (![store isKindOfClass:[NSDictionary class]]) return NO;
  BOOL cur = NO, bad = NO, custom = NO;
  if (!inspectScopeNode(store[@"AllSpacesAndDisplays"], stockURLString, &cur, &bad, &custom)) return NO;
  if (!custom || cur || bad) return NO;
  for (NSString *optKey in @[@"Idle", @"SystemDefault"]) {
    if ([store[optKey] isKindOfClass:[NSDictionary class]]) {
      BOOL c2 = NO, b2 = NO, u2 = NO;
      if (!inspectScopeNode(store[optKey], stockURLString, &c2, &b2, &u2) || b2) return NO;
    }
  }
  for (NSString *mapKey in @[@"Displays", @"Spaces"]) {
    if ([store[mapKey] isKindOfClass:[NSDictionary class]]) {
      NSDictionary *map = store[mapKey];
      for (id k in map) {
        BOOL c2 = NO, b2 = NO, u2 = NO;
        if (!inspectScopeNode(map[k], stockURLString, &c2, &b2, &u2) || b2) return NO;
      }
    }
  }
  return YES;
}

int main(int argc, const char *argv[]) {
  @autoreleasepool {
    BOOL checkOnly = NO;
    if (argc == 2 && strcmp(argv[1], "--check") == 0) {
      checkOnly = YES;
    } else if (argc > 2 || (argc == 2 && strcmp(argv[1], "--apply") != 0)) {
      fprintf(stderr, "usage: piano-wallpaper-sync [--apply | --check]\n");
      return 2;
    }

    NSDictionary<NSString *, NSString *> *env = [[NSProcessInfo processInfo] environment];
    NSString *testHome = env[@"PIANO_WALLPAPER_SYNC_TEST_HOME"];
    BOOL isTest = testHome.length > 0;
    if (!isTest && getuid() < 501) {
      return 0;
    }

    NSString *home = isTest ? testHome : NSHomeDirectory();
    if (!home.length) return 0;

    NSURL *stockURL = resolveStockWallpaperURL(env[@"PIANO_WALLPAPER_STOCK"]);
    if (!stockURL) {
      printf("piano-wallpaper-sync: stock picture unavailable\n");
      return 0;
    }
    NSString *stockURLString = stockURL.absoluteString;
    NSString *wpDir = [home stringByAppendingPathComponent:@"Library/Application Support/com.apple.wallpaper"];
    NSString *indexPath = [wpDir stringByAppendingPathComponent:@"Store/Index.plist"];
    NSString *stampPath = [wpDir stringByAppendingPathComponent:@".piano-static-v110"];
    NSString *testLogPath = env[@"PIANO_WALLPAPER_SYNC_LOG"];
    NSString *testDisplay = env[@"PIANO_WALLPAPER_SYNC_FAKE_DISPLAY"];

    NSFileManager *fm = [NSFileManager defaultManager];
    BOOL stamped = [fm fileExistsAtPath:stampPath];
    id loaded = loadPlistFile(indexPath);
    NSDictionary *existing = [loaded isKindOfClass:[NSDictionary class]] ? loaded : nil;

    if (checkOnly) {
      BOOL allClean = existing &&
          scopeIsCleanCurrentStatic(existing[@"AllSpacesAndDisplays"], stockURLString) &&
          scopeIsCleanCurrentStatic(existing[@"Idle"], stockURLString) &&
          scopeIsCleanCurrentStatic(existing[@"SystemDefault"], stockURLString);
      printf("piano-wallpaper-sync: stamped=%d static_pinned=%d\n", stamped ? 1 : 0, allClean ? 1 : 0);
      return 0;
    }

    if (!stamped) {
      syncWallpaperPreferences(home, isTest);
      if (storeIsPureCustomUserChoice(existing, stockURLString)) {
        [fm createDirectoryAtPath:wpDir withIntermediateDirectories:YES attributes:nil error:NULL];
        [[NSData data] writeToFile:stampPath options:NSDataWritingAtomic error:NULL];
        printf("piano-wallpaper-sync: kept custom user choice\n");
        return 0;
      }

      registerDesktopImageWithWorkspace(stockURL, isTest, indexPath, testDisplay, testLogPath);
      id afterWS = loadPlistFile(indexPath);
      BOOL changed = NO;
      NSDictionary *normalized = normalizeStaticStore([afterWS isKindOfClass:[NSDictionary class]] ? afterWS : existing,
                                                      stockURLString, &changed);
      if (!writeBinaryPlistAtomic(normalized, indexPath, 0644)) {
        fprintf(stderr, "piano-wallpaper-sync: failed to write Index.plist\n");
        return 1;
      }
      NSUInteger removedVideos = removeCachedAerialVideos(home);
      NSUInteger signaled = restartUserWallpaperDaemonsByExactPID(isTest, testLogPath);
      [[NSData data] writeToFile:stampPath options:NSDataWritingAtomic error:NULL];
      printf("piano-wallpaper-sync: migrated static choice (removed_mov=%lu signaled=%lu)\n",
             (unsigned long)removedVideos, (unsigned long)signaled);
      return 0;
    }

    // Already stamped (.piano-static-v110 exists): never override a user choice (custom image, color, or manual Aerial).
    BOOL cur = NO, bad = NO, custom = NO;
    BOOL hasPrimary = inspectScopeNode(existing[@"AllSpacesAndDisplays"], stockURLString, &cur, &bad, &custom);
    if (!hasPrimary || custom || (!cur && bad)) {
      printf("piano-wallpaper-sync: user choice active; untouched\n");
      return 0;
    }

    // Primary desktop choice is still our default static image: heal Idle/SystemDefault/Displays only if one drifted.
    BOOL changed = NO;
    NSDictionary *healed = normalizeStaticStore(existing, stockURLString, &changed);
    if (!changed) {
      printf("piano-wallpaper-sync: static wallpaper verified\n");
      return 0;
    }
    syncWallpaperPreferences(home, isTest);
    if (!writeBinaryPlistAtomic(healed, indexPath, 0644)) {
      fprintf(stderr, "piano-wallpaper-sync: failed to heal Index.plist\n");
      return 1;
    }
    NSUInteger signaled = restartUserWallpaperDaemonsByExactPID(isTest, testLogPath);
    printf("piano-wallpaper-sync: healed drifted scope (signaled=%lu)\n", (unsigned long)signaled);
    return 0;
  }
}
