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
//  2. Preserve explicit choices before migration and repair, including per-display, Space and idle overrides.
//     When our stock picture is active, repair missing scopes and macOS default placeholders.
//  3. On 27.3 the extension can play its built-in Golden Gate.mov beside a still picture on wake. For a confirmed still,
//     ignore the provider, end this user's running extension and refuse new hardware decoders. Enable both for an Aerial,
//     an unknown choice, the System Settings picker or the --aerials on override. --aerials off resumes automatic mode.
//  4. com.apple.screensaver idleTime is 0 (never) unless the user has set one.
//  5. Host tests pass PIANO_WALLPAPER_SYNC_TEST_HOME so no host NSWorkspace, CFPreferences, or host processes are touched.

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
#include <sys/sysctl.h>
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
    if ([url isEqualToString:@"file:///System/Library/Wallpapers/.default/DefaultAerial.jpg"]) {
      return PianoChoiceOurCurrentStatic;
    }
    if ([url isEqualToString:@"file:///System/Library/CoreServices/DefaultDesktop.heic"] ||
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
  if (![@"linked" isEqual:scopeNode[@"Type"]]) return NO;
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

// Only a positive still choice can turn aerials off. A default Idle slot beside an image and the
// SystemDefault fallback are not active desktops. Explicit choices can be local to a display or Space.
typedef struct {
  BOOL still, needsExtension, preserve, oldSeed;
} StoreChoice;

static void inspectSlot(id node, BOOL idle, NSString *stock, StoreChoice *result) {
  if (![node isKindOfClass:[NSDictionary class]]) return;
  id content = node[@"Content"] ?: node;
  if (![content isKindOfClass:[NSDictionary class]]) return;
  id choices = content[@"Choices"];
  if ([choices isKindOfClass:[NSDictionary class]]) choices = choices[@"Provider"] ? @[choices] : [choices allValues];
  if (![choices isKindOfClass:[NSArray class]]) return;
  for (id choice in choices) {
    if (![choice isKindOfClass:[NSDictionary class]]) continue;
    id provider = choice[@"Provider"];
    if (![provider isKindOfClass:[NSString class]] || ![provider length]) continue;
    NSString *name = [provider lowercaseString];
    if ([name isEqualToString:@"default"]) {
      if (!idle) result->needsExtension = YES;
      result->oldSeed = YES;
      continue;
    }
    if ([name isEqualToString:@"com.apple.wallpaper.choice.image"] ||
        [name isEqualToString:@"com.apple.wallpaper.choice.photos"] ||
        [name isEqualToString:@"com.apple.wallpaper.choice.color"]) {
      if (!idle) result->still = YES;
      PianoChoiceKind kind = classifyChoice(choice, stock);
      if (kind == PianoChoiceLegacyStatic) result->oldSeed = YES;
      else if (kind != PianoChoiceOurCurrentStatic) result->preserve = YES;
    } else {
      // Includes WallpaperAerialsExtension, choice.aerials, extension.aerials and new providers.
      result->preserve = YES;
      result->needsExtension = YES;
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

static BOOL aerialsWanted(NSString *wpDir, NSString *indexPath) {
  id store = loadPlistFile(indexPath);
  StoreChoice choice = inspectStore([store isKindOfClass:[NSDictionary class]] ? store : nil, nil);
  return !choice.still || choice.needsExtension ||
      [[NSFileManager defaultManager] fileExistsAtPath:[wpDir stringByAppendingPathComponent:@".piano-aerials-on"]];
}

// Policy 3.
static BOOL applyAerialChoice(BOOL wanted, BOOL isTest, NSString *testLogPath) {
  const char *election = wanted ? "use" : "ignore";
  BOOL ok = YES;
  if (isTest) {
    appendTestLog(testLogPath, [NSString stringWithFormat:@"aerials: election %s sysctl %d", election, wanted]);
  } else {
    // A kernel without the sysctl keeps its hardware decoders, as before.
    int value = wanted;
    if (sysctlbyname("machdep.piano_video_aerials", NULL, NULL, &value, sizeof value) && errno != ENOENT) {
      perror("piano-wallpaper-sync: machdep.piano_video_aerials");
      ok = NO;
    }
    char *const arguments[] = {"pluginkit", "-e", (char *)election, "-i", "com.apple.wallpaper.extension.aerials", NULL};
    char *const environment[] = {"PATH=/usr/bin:/bin", NULL};
    pid_t pid = 0;
    int status = 0;
    int error = posix_spawn(&pid, "/usr/bin/pluginkit", NULL, NULL, arguments, environment);
    if (error) {
      fprintf(stderr, "piano-wallpaper-sync: pluginkit: %s\n", strerror(error));
      return NO;
    }
    pid_t done;
    do { done = waitpid(pid, &status, 0); } while (done < 0 && errno == EINTR);
    if (done != pid || status) {
      ok = NO;
      fprintf(stderr, "piano-wallpaper-sync: pluginkit -e %s failed (status %d)\n", election, status);
    }
  }
  if (!wanted) endUserProcesses(@[@"WallpaperAerialsExtension"], isTest, testLogPath);
  if (!ok) return NO;
  printf("piano-wallpaper-sync: aerial extension %s\n", wanted ? "enabled" : "ignored: a still picture is chosen");
  fflush(stdout);
  return YES;
}

// Policy 4. The value belongs to this user on this host, where System Settings keeps it.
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

static void followStore(NSString *wpDir, NSString *indexPath, BOOL isTest, NSString *testLogPath, NSWorkspace *workspace) {
  __block dispatch_source_t directory, file, parent;
  __block NSInteger applied = -1;
  __block BOOL settings = NO, active = YES;
  dispatch_source_t settled = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
  void (^schedule)(int64_t) = ^(int64_t delay) {
    dispatch_source_set_timer(settled, dispatch_time(DISPATCH_TIME_NOW, delay), DISPATCH_TIME_FOREVER, 0);
  };
  dispatch_block_t changed = ^{ schedule(250 * NSEC_PER_MSEC); };
  dispatch_source_set_event_handler(settled, ^{
    @autoreleasepool {
      if (!active) return;   // The decoder sysctl is shared across login sessions.
      if (file) dispatch_source_cancel(file);
      if (directory) dispatch_source_cancel(directory);
      if (parent) dispatch_source_cancel(parent);
      parent = watchPath(wpDir, changed);   // Store replacement or --aerials marker
      directory = watchPath(indexPath.stringByDeletingLastPathComponent, changed);
      file = watchPath(indexPath, changed);
      BOOL wanted = settings || aerialsWanted(wpDir, indexPath);
      if (applied != wanted) applied = applyAerialChoice(wanted, isTest, testLogPath) ? wanted : -1;
      if (applied < 0 || !parent || !directory || !file) schedule(5 * NSEC_PER_SEC);
    }
  });
  // An ignored provider can disappear from the picker. Make it available before a selection exists.
  // Return to the store's decision when Settings leaves the foreground or the screen sleeps.
  if (workspace) {
    NSNotificationCenter *center = workspace.notificationCenter;
    NSString *bundle = @"com.apple.systempreferences";
    [center addObserverForName:NSWorkspaceSessionDidResignActiveNotification object:nil queue:[NSOperationQueue mainQueue]
                   usingBlock:^(NSNotification *note) { (void)note; active = NO; }];
    [center addObserverForName:NSWorkspaceSessionDidBecomeActiveNotification object:nil queue:[NSOperationQueue mainQueue]
                   usingBlock:^(NSNotification *note) {
      (void)note;
      active = YES;
      applied = -1;
      settings = [bundle isEqual:workspace.frontmostApplication.bundleIdentifier];
      schedule(0);
    }];
    for (NSString *event in @[NSWorkspaceWillLaunchApplicationNotification, NSWorkspaceDidActivateApplicationNotification,
                              NSWorkspaceDidTerminateApplicationNotification, NSWorkspaceScreensDidSleepNotification]) {
      [center addObserverForName:event object:nil queue:[NSOperationQueue mainQueue] usingBlock:^(NSNotification *note) {
        NSRunningApplication *app = note.userInfo[NSWorkspaceApplicationKey];
        BOOL picker = [bundle isEqual:app.bundleIdentifier];
        if ([note.name isEqual:NSWorkspaceDidTerminateApplicationNotification]) {
          if (!picker) return;
          picker = NO;
        } else if ([note.name isEqual:NSWorkspaceWillLaunchApplicationNotification] && !picker) return;
        if (settings != picker) { settings = picker; schedule(0); }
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

static int applyStaticStore(NSString *home, BOOL isTest, BOOL checkOnly, NSDictionary<NSString *, NSString *> *env);

int main(int argc, const char *argv[]) {
  @autoreleasepool {
    const char *mode = argc > 1 ? argv[1] : "--apply";
    // Read-only boot query for still-wallpaper.sh, before the Aqua uid check. No preferences or plugin changes.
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
      return !index || aerialsWanted(index.stringByDeletingLastPathComponent.stringByDeletingLastPathComponent, index);
    }
    const BOOL checkOnly = argc == 2 && !strcmp(mode, "--check"), session = argc == 2 && !strcmp(mode, "--session");
    const BOOL force = argc == 3 && !strcmp(mode, "--aerials") && (!strcmp(argv[2], "on") || !strcmp(argv[2], "off"));
    if (!checkOnly && !session && !force && !(argc <= 2 && !strcmp(mode, "--apply"))) {
      fprintf(stderr, "usage: piano-wallpaper-sync [--apply | --session | --check | --aerials on|off]\n");
      return 2;
    }

    NSDictionary<NSString *, NSString *> *env = [[NSProcessInfo processInfo] environment];
    NSString *testHome = env[@"PIANO_WALLPAPER_SYNC_TEST_HOME"];
    const BOOL isTest = testHome.length > 0;
    if (!isTest && getuid() < 501) return 0;
    NSString *home = isTest ? testHome : NSHomeDirectory();
    if (!home.length) return 0;
    NSString *wpDir = [home stringByAppendingPathComponent:@"Library/Application Support/com.apple.wallpaper"];
    NSString *indexPath = [wpDir stringByAppendingPathComponent:@"Store/Index.plist"];
    NSString *testLogPath = env[@"PIANO_WALLPAPER_SYNC_LOG"];

    if (force) {
      NSString *marker = [wpDir stringByAppendingPathComponent:@".piano-aerials-on"];
      if (!strcmp(argv[2], "off")) {
        if (unlink(marker.fileSystemRepresentation) != 0 && errno != ENOENT) {
          perror("piano-wallpaper-sync: cannot clear aerial override");
          return 1;
        }
      } else {
        [[NSFileManager defaultManager] createDirectoryAtPath:wpDir withIntermediateDirectories:YES attributes:nil error:NULL];
        if (![[NSData data] writeToFile:marker options:NSDataWritingAtomic error:NULL]) {
          fprintf(stderr, "piano-wallpaper-sync: cannot write %s\n", marker.fileSystemRepresentation);
          return 1;
        }
      }
      return applyAerialChoice(aerialsWanted(wpDir, indexPath), isTest, testLogPath) ? 0 : 1;
    }

    const int result = applyStaticStore(home, isTest, checkOnly, env);
    if (checkOnly) return result;
    defaultScreenSaverOff(isTest, testLogPath);
    if (session) followStore(wpDir, indexPath, isTest, testLogPath, isTest ? nil : [NSWorkspace sharedWorkspace]);
    return applyAerialChoice(aerialsWanted(wpDir, indexPath), isTest, testLogPath) ? result : 1;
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
          scopeIsCleanCurrentStatic(existing[@"Idle"], stockURLString) &&
          scopeIsCleanCurrentStatic(existing[@"SystemDefault"], stockURLString);
      printf("piano-wallpaper-sync: stamped=%d static_pinned=%d\n", stamped ? 1 : 0, allClean ? 1 : 0);
      return 0;
    }

    // Check every choice before NSWorkspace or the repair pass can replace a per-display or idle selection.
    StoreChoice choice = inspectStore(existing, stockURLString);
    if (choice.preserve || (!choice.still && !choice.needsExtension && [fm fileExistsAtPath:indexPath])) {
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
