// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
//
// In-session Aqua static wallpaper synchronizer (unit piano-still-wallpaper, task com.unixnu.piano-wallpaper-sync).
// On macOS 27.3, pre-login seeding of Store/Index.plist alone is insufficient if WallpaperAgent has not registered
// active NSScreen display UUIDs, if StoreIndexMigrationVersion < 10 in cfprefsd triggers first-run Sonoma migration,
// or if SystemDefault / Displays entries or a picture's missing idle part fall back to Golden Gate Aerial video
// (4207734D-74FE-4F92-B5E1-6EC8DEE24A15.mov) on screen-off -> wake or cover close -> open.
//
// The store as macOS reads it (WallpaperStoreIndex_v2 in WallpaperAgent, 27.2.1): AllSpacesAndDisplays, SystemDefault, Displays and
// Spaces (each a Default and Displays), nothing else at the top: an "Idle" there is dropped whenever the agent writes the store
// (pad1, 2026-12-30). The lock and idle picture is inside a scope: Type linked is one picture for both, individual has a Desktop and
// an Idle, and AllSpacesAndDisplays can be Type desktop, a desktop picture whose idle part is the default: the Aerial.
//
// Policy:
//  1. On first v1.1.0 Aqua login (before .piano-static-v110 exists), unless the user already selected a custom non-default
//     wallpaper, register the stock still picture on all active screens via NSWorkspace, set StoreIndexMigrationVersion=10 and
//     SonomaFirstRunMigrationPerformed=YES, pin AllSpacesAndDisplays + SystemDefault + Displays + Spaces in Index.plist
//     to the linked static image choice, unlink pre-cached aerials/videos/*.mov, restart the current user's WallpaperAgent and
//     WallpaperAerialsExtension by exact PID (proc_listpids + proc_pidpath, never killall/pkill), and write .piano-static-v110.
//  2. The still stock picture is the default, not a restriction: an account that never chose a wallpaper has it on the desktop, the
//     lock and the idle screen, from its first login on. macOS's own placeholder (Provider "default", the Aerial) is not a choice.
//     Whatever System Settings wrote, per display, Space or idle screen, is a choice and stays.
//  3. The wallpaper chosen for the desktop, still or Aerial, is on the lock and idle screen too: where no idle picture was chosen,
//     the scope becomes linked. An idle picture the user chose stays.
//     --session does 2 and 3 at login, when the store changes and when the screen sleeps, but not under System Settings' open picker.
//     What macOS undoes at once is not repeated at once: that would be an endless restart of its agent.
//  4. An Aerial is never refused. Version 1.3.0 set this user's election of the extension to ignore beside a still picture; the first
//     login after it gives the extension back.
//  5. com.apple.screensaver idleTime is 0 (never) unless the user has set one.
//  6. Host tests pass PIANO_WALLPAPER_SYNC_TEST_HOME so no host NSWorkspace, CFPreferences, or host processes are touched.

#import <AppKit/AppKit.h>
#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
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

// The stock still picture, and still-wallpaper.sh's link to it. System Settings finds the current wallpaper among the pictures it lists:
// for the hidden file itself it has none, and its preview is a question mark.
static NSString *const kStockPicture = @"/System/Library/Wallpapers/.default/DefaultAerial.jpg";
static NSString *const kStockLink = @"/Library/Desktop Pictures/Golden Gate.jpg";

static NSURL *resolveStockWallpaperURL(NSString *testStock) {
  if (testStock.length) {
    if ([[NSFileManager defaultManager] isReadableFileAtPath:testStock]) {
      return [NSURL fileURLWithPath:testStock isDirectory:NO];
    }
    return nil;
  }
  NSArray<NSString *> *candidates = @[
    kStockLink,
    kStockPicture,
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

static NSDictionary *choiceConfiguration(NSDictionary *choice) {
  id cfg = choice[@"Configuration"];
  if ([cfg isKindOfClass:[NSData class]] && [(NSData *)cfg length] > 0) {
    cfg = [NSPropertyListSerialization propertyListWithData:cfg options:0 format:NULL error:NULL];
  }
  return [cfg isKindOfClass:[NSDictionary class]] ? cfg : nil;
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
  NSDictionary *cfgDict = choiceConfiguration(choice);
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
    if ((stockURLString.length && [url isEqualToString:stockURLString]) ||
        [url isEqualToString:[NSURL fileURLWithPath:kStockLink isDirectory:NO].absoluteString]) {
      // Up to 1.3.0 the type was imageFile: macOS cannot read that and plays the Aerial in its place.
      return [@"systemDesktopPicture" isEqual:choiceConfiguration(choice)[@"type"]] ? PianoChoiceOurCurrentStatic : PianoChoiceLegacyStatic;
    }
    if ([url isEqualToString:[NSURL fileURLWithPath:kStockPicture isDirectory:NO].absoluteString] ||   // up to 1.3.7
        [url isEqualToString:@"file:///System/Library/CoreServices/DefaultDesktop.heic"] ||
        [url isEqualToString:@"file:///System/Library/Wallpapers/.default/DefaultAerial.heic"] ||
        [url isEqualToString:@"file:///usr/local/share/piano/wallpaper/still.png"] ||
        [url isEqualToString:@"file:///private/var/piano/wallpaper/still.png"]) {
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
  // One picture for the desktop, lock and idle screen: linked, or as macOS splits it, with the same picture in both parts.
  const BOOL both = [@"individual" isEqual:scopeNode[@"Type"]] && scopeNode[@"Desktop"] && scopeNode[@"Idle"];
  if (![@"linked" isEqual:scopeNode[@"Type"]] && !both) return NO;
  BOOL cur = NO, bad = NO, custom = NO;
  if (!inspectScopeNode(scopeNode, stockURLString, &cur, &bad, &custom)) return NO;
  return cur && !bad && !custom;
}

// The choice as macOS 27.3 writes it for NSWorkspace's setDesktopImageURL. With the type imageFile the image extension fails with
// NSCocoaErrorDomain 4865 ("Failed to create Wallpaper") and the agent plays the default Aerial (pad1, 2026-12-30). System Settings compares
// the configuration with its gallery's byte for byte (type before url).
static NSDictionary *makeStaticLinkedNode(NSString *stockURLString) {
  NSData *cfg = binaryPlist(@{
    @"type": @"systemDesktopPicture",
    @"url": @{@"relative": stockURLString},
  });
  NSDictionary *choice = @{
    @"Configuration": cfg ?: [NSData data],
    @"Files": @[],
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

static void appendTestLog(NSString *testLogPath, NSString *line) {
  if (!testLogPath.length) return;
  FILE *log = fopen(testLogPath.fileSystemRepresentation, "a");
  if (!log) return;
  fprintf(log, "%s\n", line.UTF8String);
  fclose(log);
}

// Ends this user's processes with one of these names; launchd or the wallpaper agent starts those still wanted again.
static NSUInteger endUserProcesses(NSArray<NSString *> *names, BOOL isTest, NSString *testLogPath) {
  if (isTest) {
    appendTestLog(testLogPath, [@"restart-exact-pid: " stringByAppendingString:[names componentsJoinedByString:@" "]]);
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
      if ([names containsObject:execPath.lastPathComponent]) {
        if (kill(pid, SIGTERM) == 0) count++;
      }
    }
  }
  free(pids);
  return count;
}

static NSUInteger restartUserWallpaperDaemonsByExactPID(BOOL isTest, NSString *testLogPath) {
  return endUserProcesses(@[@"WallpaperAgent", @"WallpaperAerialsExtension"], isTest, testLogPath);
}

// A default Idle slot beside an image and the SystemDefault fallback are not active desktops.
// Explicit choices can be local to a display or Space.
typedef struct {
  BOOL still, aerial, preserve, oldSeed;
} StoreChoice;

static BOOL isStillProvider(NSString *provider) {
  return [@[@"com.apple.wallpaper.choice.image", @"com.apple.wallpaper.choice.photos", @"com.apple.wallpaper.choice.color"]
      containsObject:provider.lowercaseString];
}

// The choices of a slot's content: an array, or one dictionary or a dictionary of them. nil: none, or a form not known here.
static NSArray *contentChoices(NSDictionary *content) {
  id choices = content[@"Choices"];
  if ([choices isKindOfClass:[NSDictionary class]]) choices = choices[@"Provider"] ? @[choices] : [choices allValues];
  return [choices isKindOfClass:[NSArray class]] ? choices : nil;
}

// The Golden Gate sunset Aerial is stored as Provider "default" too when the user picks it in System Settings, but with option values
// ({values = {}}). The placeholder macOS makes by itself has the string "$null" there (pad1 and a Mac, 27.3 and 27.2.1).
static BOOL defaultWasPicked(NSDictionary *content) {
  return [content[@"EncodedOptionValues"] ?: content[@"OptionValues"] isKindOfClass:[NSData class]];
}

static void inspectSlot(id node, BOOL idle, NSString *stock, StoreChoice *result) {
  if (![node isKindOfClass:[NSDictionary class]]) return;
  id content = node[@"Content"] ?: node;
  if (![content isKindOfClass:[NSDictionary class]]) return;
  NSArray *choices = contentChoices(content);
  for (id choice in choices) {
    if (![choice isKindOfClass:[NSDictionary class]]) continue;
    id provider = choice[@"Provider"];
    if (![provider isKindOfClass:[NSString class]] || ![provider length]) continue;
    NSString *name = [provider lowercaseString];
    if ([name isEqualToString:@"default"]) {
      if (!idle) result->aerial = YES;
      if (defaultWasPicked(content)) result->preserve = YES;
      else result->oldSeed = YES;
      continue;
    }
    if (isStillProvider(name)) {
      if (!idle) result->still = YES;
      PianoChoiceKind kind = classifyChoice(choice, stock);
      if (kind == PianoChoiceLegacyStatic) result->oldSeed = YES;
      else if (kind != PianoChoiceOurCurrentStatic) result->preserve = YES;
    } else {
      // Includes WallpaperAerialsExtension, choice.aerials, extension.aerials and new providers.
      result->preserve = YES;
      result->aerial = YES;
    }
  }
}

// Follow only wallpaper scopes. Provider names in history, SystemDefault, and other metadata
// do not describe an active choice. A Space can contain its own Default and display overrides.
static void inspectScope(id scope, BOOL idle, NSString *stock, StoreChoice *result) {
  if (![scope isKindOfClass:[NSDictionary class]]) return;
  inspectSlot(scope, idle, stock, result);
  for (NSString *key in @[@"AllSpacesAndDisplays", @"Default", @"Linked", @"Desktop", @"Idle"]) {
    if (scope[key]) inspectScope(scope[key], idle || [key isEqual:@"Idle"], stock, result);
  }
  for (NSString *key in @[@"Spaces", @"Displays"]) {
    id children = scope[key];
    if ([children isKindOfClass:[NSDictionary class]]) children = [children allValues];
    if ([children isKindOfClass:[NSArray class]]) {
      for (id child in children) inspectScope(child, idle, stock, result);
    }
  }
}

static StoreChoice inspectStore(NSDictionary *store, NSString *stock) {
  StoreChoice result = {};
  inspectScope(store, NO, stock, &result);
  return result;
}

// Policy 2: a store macOS can read, in which every active entry is its placeholder, our stock picture or an earlier seed.
static BOOL storeIsUnchosen(NSDictionary *store, NSString *stock) {
  BOOL known = NO;
  for (NSString *key in @[@"AllSpacesAndDisplays", @"SystemDefault", @"Displays", @"Spaces"]) {
    known = known || [store[key] isKindOfClass:[NSDictionary class]];
  }
  return known && !inspectStore(store, stock).preserve;
}

// Policy 4, once for each user. The stamp and the old override marker are the only traces of the refusal.
static void returnAerialExtension(NSString *wpDir, BOOL isTest, NSString *testLogPath) {
  NSString *stamp = [wpDir stringByAppendingPathComponent:@".piano-aerials-returned"];
  if ([[NSFileManager defaultManager] fileExistsAtPath:stamp]) return;
  if (isTest) {
    appendTestLog(testLogPath, @"aerials: election use");
  } else {
    char *const arguments[] = {"pluginkit", "-e", "use", "-i", "com.apple.wallpaper.extension.aerials", NULL};
    char *const environment[] = {"PATH=/usr/bin:/bin", NULL};
    pid_t pid = 0, done;
    int status = 0;
    const int error = posix_spawn(&pid, "/usr/bin/pluginkit", NULL, NULL, arguments, environment);
    if (error) {
      fprintf(stderr, "piano-wallpaper-sync: pluginkit: %s\n", strerror(error));
      return;
    }
    do { done = waitpid(pid, &status, 0); } while (done < 0 && errno == EINTR);
    if (done != pid || status) {   // no stamp: the next login tries again
      fprintf(stderr, "piano-wallpaper-sync: pluginkit -e use failed (status %d)\n", status);
      return;
    }
  }
  unlink([wpDir stringByAppendingPathComponent:@".piano-aerials-on"].fileSystemRepresentation);
  [[NSFileManager defaultManager] createDirectoryAtPath:wpDir withIntermediateDirectories:YES attributes:nil error:NULL];
  [[NSData data] writeToFile:stamp options:NSDataWritingAtomic error:NULL];
  printf("piano-wallpaper-sync: aerial extension enabled\n");
}

// Policy 5. The value belongs to this user on this host, where System Settings keeps it.
static void defaultScreenSaverOff(BOOL isTest, NSString *testLogPath) {
  if (isTest) {
    appendTestLog(testLogPath, @"screensaver: idleTime 0 unless set");
    return;
  }
  CFStringRef domain = CFSTR("com.apple.screensaver"), key = CFSTR("idleTime");
  CFPropertyListRef set = CFPreferencesCopyValue(key, domain, kCFPreferencesCurrentUser, kCFPreferencesCurrentHost);
  if (set) {
    CFRelease(set);
    return;
  }
  CFPreferencesSetValue(key, (__bridge CFNumberRef)@0, domain, kCFPreferencesCurrentUser, kCFPreferencesCurrentHost);
  CFPreferencesSynchronize(domain, kCFPreferencesCurrentUser, kCFPreferencesCurrentHost);
}

// Watch both the directory (atomic saves) and the file (in-place edits). Reopen on each change
// before sampling the store so the first apply and subsequent inode changes have no blind window.
static dispatch_source_t watchPath(NSString *path, dispatch_block_t changed) {
  int fd = open(path.fileSystemRepresentation, O_EVTONLY | O_CLOEXEC);
  if (fd < 0) return nil;
  dispatch_source_t source = dispatch_source_create(DISPATCH_SOURCE_TYPE_VNODE, (uintptr_t)fd,
      DISPATCH_VNODE_WRITE | DISPATCH_VNODE_DELETE | DISPATCH_VNODE_RENAME | DISPATCH_VNODE_REVOKE,
      dispatch_get_main_queue());
  if (!source) { close(fd); return nil; }
  dispatch_source_set_event_handler(source, changed);
  dispatch_source_set_cancel_handler(source, ^{ close(fd); });
  dispatch_resume(source);
  return source;
}

static NSArray *slotProviders(id slot) {
  id content = [slot isKindOfClass:[NSDictionary class]] ? slot[@"Content"] : nil;
  if (![content isKindOfClass:[NSDictionary class]] || !content[@"Choices"]) return @[];
  NSArray *choices = contentChoices(content);
  if (!choices) return @[@""];   // something is there that is not understood: not an unchosen slot
  NSMutableArray *providers = [NSMutableArray array];
  for (id choice in choices) {
    id provider = [choice isKindOfClass:[NSDictionary class]] ? choice[@"Provider"] : nil;
    [providers addObject:[provider isKindOfClass:[NSString class]] ? provider : @""];
  }
  return providers;
}

// Absent, or only macOS's own placeholder: nobody chose it.
static BOOL slotIsUnchosen(id slot) {
  if ([slot isKindOfClass:[NSDictionary class]] && [slot[@"Content"] isKindOfClass:[NSDictionary class]] &&
      defaultWasPicked(slot[@"Content"])) return NO;
  for (NSString *provider in slotProviders(slot)) {
    if ([provider caseInsensitiveCompare:@"default"] != NSOrderedSame) return NO;
  }
  return YES;
}

// The scope with its desktop wallpaper on the idle screen too, or the scope itself when there is nothing to repair.
static id linkDesktopScope(id scope, NSMutableArray *repaired) {
  if (![scope isKindOfClass:[NSDictionary class]] || ![@[@"individual", @"desktop"] containsObject:scope[@"Type"] ?: @""] ||
      slotIsUnchosen(scope[@"Desktop"]) || !slotIsUnchosen(scope[@"Idle"])) {
    return scope;
  }
  NSDictionary *desktop = scope[@"Desktop"];
  [repaired addObject:@[desktop[@"Content"], desktop[@"LastSet"] ?: @0]];
  return @{@"Type": @"linked", @"Linked": desktop};
}

static id linkDesktopScopes(id scopes, NSMutableArray *repaired) {
  if (![scopes isKindOfClass:[NSDictionary class]]) return scopes;
  NSMutableDictionary *result = [scopes mutableCopy];
  for (id key in [[scopes allKeys] sortedArrayUsingSelector:@selector(compare:)]) result[key] = linkDesktopScope(scopes[key], repaired);
  return result;
}

static BOOL scopeChoosesIdle(id scope) {
  if (![scope isKindOfClass:[NSDictionary class]]) return NO;
  return !slotIsUnchosen([@"linked" isEqual:scope[@"Type"]] ? scope[@"Linked"] : scope[@"Idle"]);
}

static NSDictionary *linkDesktopStore(NSDictionary *store, NSMutableArray *repaired) {
  NSMutableDictionary *result = [store mutableCopy];
  NSMutableArray *others = [NSMutableArray array];   // every scope but AllSpacesAndDisplays
  if ([store[@"Displays"] isKindOfClass:[NSDictionary class]]) [others addObjectsFromArray:[store[@"Displays"] allValues]];
  result[@"Displays"] = linkDesktopScopes(store[@"Displays"], repaired);
  if ([store[@"Spaces"] isKindOfClass:[NSDictionary class]]) {
    NSMutableDictionary *spaces = [store[@"Spaces"] mutableCopy];
    for (id key in [[store[@"Spaces"] allKeys] sortedArrayUsingSelector:@selector(compare:)]) {
      if (![spaces[key] isKindOfClass:[NSDictionary class]]) continue;
      NSMutableDictionary *space = [spaces[key] mutableCopy];
      if (space[@"Default"]) [others addObject:space[@"Default"]];
      if ([space[@"Displays"] isKindOfClass:[NSDictionary class]]) [others addObjectsFromArray:[space[@"Displays"] allValues]];
      space[@"Default"] = linkDesktopScope(space[@"Default"], repaired);
      space[@"Displays"] = linkDesktopScopes(space[@"Displays"], repaired);
      spaces[key] = space;
    }
    result[@"Spaces"] = spaces;
  }
  // Type desktop leaves the idle picture to the other scopes. One the user chose there would be hidden by a linked scope.
  BOOL idleElsewhere = NO;
  if ([@"desktop" isEqual:[store[@"AllSpacesAndDisplays"] isKindOfClass:[NSDictionary class]] ? store[@"AllSpacesAndDisplays"][@"Type"] : nil]) {
    for (id scope in others) idleElsewhere = idleElsewhere || scopeChoosesIdle(scope);
  }
  if (!idleElsewhere) result[@"AllSpacesAndDisplays"] = linkDesktopScope(store[@"AllSpacesAndDisplays"], repaired);
  return result;
}

static NSDictionary *stockScopes(id scopes, NSDictionary *linked, NSString *stock, BOOL *changed) {
  if (![scopes isKindOfClass:[NSDictionary class]]) {
    *changed = YES;
    return @{};
  }
  NSMutableDictionary *result = [scopes mutableCopy];
  for (id key in scopes) {
    if (scopeIsCleanCurrentStatic(scopes[key], stock)) continue;
    result[key] = linked;
    *changed = YES;
  }
  return result;
}

static NSDictionary *normalizeStaticStore(NSDictionary *existing, NSString *stock, BOOL *outChanged) {
  NSMutableDictionary *store = [existing isKindOfClass:[NSDictionary class]] ? [existing mutableCopy] : [NSMutableDictionary dictionary];
  NSDictionary *linked = scopeIsCleanCurrentStatic(store[@"AllSpacesAndDisplays"], stock) ? store[@"AllSpacesAndDisplays"]
                                                                                          : makeStaticLinkedNode(stock);
  BOOL changed = NO;
  for (NSString *key in @[@"AllSpacesAndDisplays", @"SystemDefault"]) {
    if (scopeIsCleanCurrentStatic(store[key], stock)) continue;
    store[key] = linked;
    changed = YES;
  }
  store[@"Displays"] = stockScopes(store[@"Displays"], linked, stock, &changed);
  // A Space is a Default and Displays. Earlier versions put a picture in its place, which macOS cannot read.
  NSMutableDictionary *spaces = [NSMutableDictionary dictionary];
  if ([store[@"Spaces"] isKindOfClass:[NSDictionary class]]) {
    for (id key in store[@"Spaces"]) {
      NSDictionary *space = [store[@"Spaces"][key] isKindOfClass:[NSDictionary class]] ? store[@"Spaces"][key] : @{};
      const BOOL clean = scopeIsCleanCurrentStatic(space[@"Default"], stock);
      changed = changed || !clean;
      spaces[key] = @{@"Default": clean ? space[@"Default"] : linked, @"Displays": stockScopes(space[@"Displays"], linked, stock, &changed)};
    }
  } else {
    changed = YES;
  }
  store[@"Spaces"] = spaces;
  if (outChanged) *outChanged = changed;
  return store;
}

// The least time between two repairs of the same choice.
#ifndef REPAIR_AGAIN_SECONDS
#define REPAIR_AGAIN_SECONDS 60
#endif

typedef struct {
  NSArray *__strong what;
  uint64_t when;
} LastRepair;

// Policies 2 and 3. A new choice has a new LastSet. The same scopes again mean that macOS put them back: at once, because of the
// restart, and then they wait for the next change of the store or sleep of the screen; or later, and then they are repaired again.
static void repairStore(NSString *home, NSString *stock, LastRepair *last, BOOL isTest, NSString *testLogPath) {
  NSString *indexPath = [home stringByAppendingPathComponent:@"Library/Application Support/com.apple.wallpaper/Store/Index.plist"];
  NSData *before = [NSData dataWithContentsOfFile:indexPath];
  id store = loadPlistFile(indexPath);
  if (![store isKindOfClass:[NSDictionary class]]) return;
  NSMutableArray *repaired = [NSMutableArray array];
  NSDictionary *result;
  const BOOL unchosen = stock.length && storeIsUnchosen(store, stock);
  if (unchosen) {
    BOOL changed = NO;
    result = normalizeStaticStore(store, stock, &changed);
    if (changed) [repaired addObject:@"default"];
  } else {
    result = linkDesktopStore(store, repaired);
  }
  if (!repaired.count) return;
  const uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC);
  if ([repaired isEqual:last->what] && now - last->when < REPAIR_AGAIN_SECONDS * NSEC_PER_SEC) {
    printf("piano-wallpaper-sync: macOS put the same choice back at once; left for now\n");
    fflush(stdout);
    return;
  }
  // A choice made since the read has woken the watcher again; it must not be overwritten.
  if (![before isEqual:[NSData dataWithContentsOfFile:indexPath]]) return;
  if (unchosen) syncWallpaperPreferences(home, isTest);
  if (!writeBinaryPlistAtomic(result, indexPath, 0644)) {
    fprintf(stderr, "piano-wallpaper-sync: failed to repair Index.plist\n");
    return;
  }
  last->what = repaired;
  last->when = now;
  const NSUInteger signaled = restartUserWallpaperDaemonsByExactPID(isTest, testLogPath);
  printf("piano-wallpaper-sync: %s (signaled=%lu)\n",
         unchosen ? "no wallpaper chosen: the still stock picture is on every screen" : "the desktop wallpaper is the idle picture too",
         (unsigned long)signaled);
  fflush(stdout);
}

static void followStore(NSString *home, NSString *stock, BOOL isTest, NSString *testLogPath, NSWorkspace *workspace) {
  NSString *wpDir = [home stringByAppendingPathComponent:@"Library/Application Support/com.apple.wallpaper"];
  NSString *indexPath = [wpDir stringByAppendingPathComponent:@"Store/Index.plist"];
  __block dispatch_source_t directory, file, parent;
  __block LastRepair last = {};
  __block BOOL settings = NO;
  dispatch_source_t settled = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
  void (^schedule)(int64_t) = ^(int64_t delay) {
    dispatch_source_set_timer(settled, dispatch_time(DISPATCH_TIME_NOW, delay), DISPATCH_TIME_FOREVER, 0);
  };
  dispatch_block_t changed = ^{ schedule(250 * NSEC_PER_MSEC); };
  dispatch_source_set_event_handler(settled, ^{
    @autoreleasepool {
      if (file) dispatch_source_cancel(file);
      if (directory) dispatch_source_cancel(directory);
      if (parent) dispatch_source_cancel(parent);
      parent = watchPath(wpDir, changed);   // Store replacement
      directory = watchPath(indexPath.stringByDeletingLastPathComponent, changed);
      file = watchPath(indexPath, changed);
      if (!settings) {
        LastRepair repair = last;
        repairStore(home, stock, &repair, isTest, testLogPath);
        last = repair;
      }
      if (!parent) schedule(5 * NSEC_PER_SEC);   // a missing Store or Index.plist wakes the watch above it
    }
  });
  // A repair restarts the wallpaper agent, so it waits until Settings leaves the foreground or the screen sleeps.
  if (workspace) {
    NSNotificationCenter *center = workspace.notificationCenter;
    NSString *bundle = @"com.apple.systempreferences";
    for (NSString *event in @[NSWorkspaceDidActivateApplicationNotification, NSWorkspaceDidTerminateApplicationNotification,
                              NSWorkspaceScreensDidSleepNotification]) {
      [center addObserverForName:event object:nil queue:[NSOperationQueue mainQueue] usingBlock:^(NSNotification *note) {
        NSRunningApplication *app = note.userInfo[NSWorkspaceApplicationKey];
        BOOL picker = [bundle isEqual:app.bundleIdentifier];
        if ([note.name isEqual:NSWorkspaceDidTerminateApplicationNotification]) {
          if (!picker) return;
          picker = NO;
        }
        // The sleeping screen is also the moment for a repair that was left: nobody sees it, and the lock screen comes next.
        const BOOL sleeping = [note.name isEqual:NSWorkspaceScreensDidSleepNotification];
        if (settings != picker || sleeping) { settings = picker; schedule(0); }
      }];
    }
    settings = [bundle isEqual:workspace.frontmostApplication.bundleIdentifier];
  }
  schedule(0);
  dispatch_resume(settled);
  [[NSRunLoop mainRunLoop] run];
}

static void registerDesktopImageWithWorkspace(NSURL *stockURL, BOOL isTest,
                                              NSString *indexPath, NSString *testDisplayUUID,
                                              NSString *testLogPath) {
  if (isTest) {
    if (testLogPath.length) {
      NSString *line = [NSString stringWithFormat:@"nsworkspace-set:%@\n", stockURL.absoluteString];
      appendTestLog(testLogPath, [line substringToIndex:line.length - 1]);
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
  // A first login can wait ten seconds for a screen. Recheck before changing any desktop.
  if (inspectStore(loadPlistFile(indexPath), stockURL.absoluteString).preserve) return;
  for (NSScreen *screen in screens) {
    NSError *err = nil;
    [[NSWorkspace sharedWorkspace] setDesktopImageURL:stockURL forScreen:screen options:@{} error:&err];
  }
  if (screens.count > 0) {
    usleep(300000);
  }
}

static int applyStaticStore(NSString *home, BOOL isTest, BOOL checkOnly, NSDictionary<NSString *, NSString *> *env);

int main(int argc, const char *argv[]) {
  @autoreleasepool {
    const char *mode = argc > 1 ? argv[1] : "--apply";
    // Read-only boot query for still-wallpaper.sh, before the Aqua uid check. Nothing is changed.
    if (argc == 3 && !strcmp(mode, "--is-seed")) {
      NSString *path = [NSString stringWithUTF8String:argv[2]];
      id store = path ? loadPlistFile(path) : nil;
      if (![store isKindOfClass:[NSDictionary class]]) return 1;
      StoreChoice choice = inspectStore(store, nil);
      inspectScope(store[@"SystemDefault"], NO, nil, &choice);
      return !choice.oldSeed || choice.preserve;
    }
    if (argc == 3 && !strcmp(mode, "--is-still")) {
      NSString *index = [NSString stringWithUTF8String:argv[2]];
      id store = index ? loadPlistFile(index) : nil;
      StoreChoice choice = inspectStore([store isKindOfClass:[NSDictionary class]] ? store : nil, nil);
      return !choice.still || choice.aerial;
    }
    const BOOL checkOnly = argc == 2 && !strcmp(mode, "--check"), session = argc == 2 && !strcmp(mode, "--session");
    if (!checkOnly && !session && !(argc <= 2 && !strcmp(mode, "--apply"))) {
      fprintf(stderr, "usage: piano-wallpaper-sync [--apply | --session | --check]\n");
      return 2;
    }

    NSDictionary<NSString *, NSString *> *env = [[NSProcessInfo processInfo] environment];
    NSString *testHome = env[@"PIANO_WALLPAPER_SYNC_TEST_HOME"];
    const BOOL isTest = testHome.length > 0;
    if (!isTest && getuid() < 501) return 0;
    NSString *home = isTest ? testHome : NSHomeDirectory();
    if (!home.length) return 0;
    NSString *wpDir = [home stringByAppendingPathComponent:@"Library/Application Support/com.apple.wallpaper"];
    NSString *testLogPath = env[@"PIANO_WALLPAPER_SYNC_LOG"];

    const int result = applyStaticStore(home, isTest, checkOnly, env);
    if (checkOnly) return result;
    defaultScreenSaverOff(isTest, testLogPath);
    returnAerialExtension(wpDir, isTest, testLogPath);
    NSString *stock = resolveStockWallpaperURL(env[@"PIANO_WALLPAPER_STOCK"]).absoluteString;
    if (session) followStore(home, stock, isTest, testLogPath, isTest ? nil : [NSWorkspace sharedWorkspace]);
    LastRepair last = {};
    repairStore(home, stock, &last, isTest, testLogPath);
    return result;
  }
}

static int applyStaticStore(NSString *home, BOOL isTest, BOOL checkOnly, NSDictionary<NSString *, NSString *> *env) {
  @autoreleasepool {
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
          scopeIsCleanCurrentStatic(existing[@"SystemDefault"], stockURLString);
      printf("piano-wallpaper-sync: stamped=%d static_pinned=%d\n", stamped ? 1 : 0, allClean ? 1 : 0);
      return 0;
    }

    // Check every choice before NSWorkspace or the repair pass can replace a per-display or idle selection.
    if (existing ? !storeIsUnchosen(existing, stockURLString) : [fm fileExistsAtPath:indexPath]) {
      if (!stamped) [[NSData data] writeToFile:stampPath options:NSDataWritingAtomic error:NULL];
      printf("piano-wallpaper-sync: %s\n", stamped ? "user choice active; untouched" : "kept custom user choice");
      return 0;
    }

    if (!stamped) {
      syncWallpaperPreferences(home, isTest);
      registerDesktopImageWithWorkspace(stockURL, isTest, indexPath, testDisplay, testLogPath);
      id afterWS = loadPlistFile(indexPath);
      // NSWorkspace can wait for displays. Keep any choice made during that wait.
      if ([afterWS isKindOfClass:[NSDictionary class]] && inspectStore(afterWS, stockURLString).preserve) return 0;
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

    return 0;   // repairStore does the rest, at every login and while the session runs
  }
}
