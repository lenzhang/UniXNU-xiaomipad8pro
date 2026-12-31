// SPDX-License-Identifier: GPL-2.0-or-later
// Pre-stage and pre-approve the installed PianoCamera CoreMediaIO system extension in /Library/SystemExtensions/db.plist
// so Photo Booth, FaceTime and other camera clients discover the front and rear cameras out of the box without manual
// user approval in System Settings. Zero personal identifiers: CDHash and optional Team ID come solely from the installed
// /Applications/PianoCamera.app Mach-O CodeDirectories (no team for the shipped ad-hoc package).
#import <CommonCrypto/CommonDigest.h>
#import <Foundation/Foundation.h>
#import <SystemExtensions/SystemExtensions.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/xattr.h>
#include <unistd.h>

static NSString *const kHostId = @"com.unixnu.PianoCamera";
static NSString *const kExtId = @"com.unixnu.PianoCamera.Extension";
static NSString *const kExtName = @"com.unixnu.PianoCamera.Extension.systemextension";
static NSString *const kAppPath = @"/Applications/PianoCamera.app";
static NSString *const kOriginPath = @"/Applications/PianoCamera.app/Contents/Library/SystemExtensions/com.unixnu.PianoCamera.Extension.systemextension";
static NSString *const kSysextRoot = @"/Library/SystemExtensions";
static NSString *const kKillSwitch = @"/private/var/db/piano-userland/camera-activate/off";
static NSString *const kNoTeam = @"!none";   // sysextd's own word for code without a Team ID (27.2, 27.3)
static NSString *const kZeroBootUuid = @"00000000-0000-0000-0000-000000000000";

static const char *const kSysextdPath = "/System/Library/Frameworks/SystemExtensions.framework/Versions/A/Helpers/sysextd";
static const char *const kCmioAssistantPath = "/System/Library/Frameworks/CoreMediaIO.framework/Versions/A/Resources/com.apple.cmio.registerassistantservice";

static uint32_t readLE32(const uint8_t *p)
{
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t readBE32(const uint8_t *p)
{
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static BOOL isValidTeamId(const char *s, size_t len)
{
  if (len != 10) return NO;
  for (size_t i = 0; i < 10; ++i) {
    const char c = s[i];
    if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) return NO;
  }
  return YES;
}

static void sha256Bytes(const void *data, size_t len, uint8_t out[CC_SHA256_DIGEST_LENGTH])
{
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
  CC_SHA256(data, (CC_LONG)len, out);
#pragma clang diagnostic pop
}

static void sha1Bytes(const void *data, size_t len, uint8_t out[CC_SHA1_DIGEST_LENGTH])
{
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
  CC_SHA1(data, (CC_LONG)len, out);
#pragma clang diagnostic pop
}

// Extract the 20-byte truncated SHA-256 CodeDirectory CDHash (40 lowercase hex chars) and Team ID ("" when ad-hoc).
static BOOL parseMachoSignature(NSData *data, NSString **outCdhash, NSString **outTeam)
{
  const uint8_t *bytes = (const uint8_t *)data.bytes;
  const size_t total = data.length;
  if (!bytes || total < 32) return NO;
  if (readLE32(bytes) != 0xfeedfacfu) return NO;
  const uint32_t cputype = readLE32(bytes + 4), cpusubtype = readLE32(bytes + 8), ncmds = readLE32(bytes + 16);
  if (cputype != 16777228u || (cpusubtype & 0xffu) != 0) return NO;

  size_t off = 32;
  for (uint32_t i = 0; i < ncmds; ++i) {
    if (off + 8 > total) return NO;
    const uint32_t cmd = readLE32(bytes + off), cmdsize = readLE32(bytes + off + 4);
    if (cmdsize < 8 || off + cmdsize > total) return NO;
    if (cmd == 0x1du) {   // LC_CODE_SIGNATURE
      if (cmdsize < 16) return NO;
      const uint32_t sigOff = readLE32(bytes + off + 8), sigSize = readLE32(bytes + off + 12);
      if (sigSize < 12 || (uint64_t)sigOff + sigSize > total) return NO;
      const uint8_t *blob = bytes + sigOff;
      if (readBE32(blob) != 0xfade0cc0u) return NO;
      const uint32_t count = readBE32(blob + 8);
      if (12ull + 8ull * count > sigSize) return NO;
      for (uint32_t s = 0; s < count; ++s) {
        const uint32_t child = readBE32(blob + 12 + 8 * s + 4);
        if ((uint64_t)child + 44 > sigSize) return NO;
        const uint32_t cdMagic = readBE32(blob + child), cdLen = readBE32(blob + child + 4), version = readBE32(blob + child + 8);
        if (cdMagic == 0xfade0c02u && blob[child + 37] == 2) {   // SHA-256 CodeDirectory
          if ((uint64_t)child + cdLen > sigSize) return NO;
          uint8_t digest[CC_SHA256_DIGEST_LENGTH];
          sha256Bytes(blob + child, cdLen, digest);
          char hex[41];
          for (int k = 0; k < 20; ++k) snprintf(hex + 2 * k, 3, "%02x", digest[k]);
          hex[40] = '\0';
          NSString *team = @"";
          if (version >= 0x20200u && cdLen >= 52) {
            const uint32_t teamOff = readBE32(blob + child + 48);
            if (teamOff != 0) {
              if (teamOff >= cdLen) return NO;
              const char *start = (const char *)(blob + child + teamOff);
              const size_t maxLen = cdLen - teamOff;
              const void *nul = memchr(start, '\0', maxLen);
              if (!nul) return NO;
              const size_t tlen = (const char *)nul - start;
              if (!isValidTeamId(start, tlen)) return NO;
              team = [[NSString alloc] initWithBytes:start length:tlen encoding:NSASCIIStringEncoding];
            }
          }
          *outCdhash = [NSString stringWithUTF8String:hex];
          *outTeam = team;
          return YES;
        }
      }
      return NO;
    }
    off += cmdsize;
  }
  return NO;
}

// RFC 4122 UUIDv5(NAMESPACE_URL, "unixnu-piano-camera:<ext>:<host>") uppercase, matching bake-sysext.py.
static NSString *computeStagedUuid(NSString *extCdhash, NSString *hostCdhash)
{
  static const uint8_t kNamespaceUrl[16] = {
    0x6b, 0xa7, 0xb8, 0x11, 0x9d, 0xad, 0x11, 0xd1,
    0x80, 0xb4, 0x00, 0xc0, 0x4f, 0xd4, 0x30, 0xc8
  };
  NSString *label = [NSString stringWithFormat:@"unixnu-piano-camera:%@:%@", extCdhash, hostCdhash];
  NSData *utf8 = [label dataUsingEncoding:NSUTF8StringEncoding];
  NSMutableData *buf = [NSMutableData dataWithBytes:kNamespaceUrl length:sizeof(kNamespaceUrl)];
  [buf appendData:utf8];
  uint8_t sha[CC_SHA1_DIGEST_LENGTH];
  sha1Bytes(buf.bytes, buf.length, sha);
  sha[6] = (uint8_t)((sha[6] & 0x0fu) | 0x50u);
  sha[8] = (uint8_t)((sha[8] & 0x3fu) | 0x80u);
  return [NSString stringWithFormat:@"%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
          sha[0], sha[1], sha[2], sha[3], sha[4], sha[5], sha[6], sha[7],
          sha[8], sha[9], sha[10], sha[11], sha[12], sha[13], sha[14], sha[15]];
}

static NSString *rooted(NSString *root, NSString *absPath)
{
  return root.length ? [root stringByAppendingString:absPath] : absPath;
}

static BOOL isSymlinkPath(NSString *path)
{
  struct stat st;
  return lstat(path.fileSystemRepresentation, &st) == 0 && S_ISLNK(st.st_mode);
}

static BOOL ensureSafeParents(NSString *root, NSString *absPath)
{
  NSArray<NSString *> *parts = [absPath componentsSeparatedByString:@"/"];
  NSString *cur = @"";
  for (NSString *part in parts) {
    if (!part.length) continue;
    cur = [cur stringByAppendingFormat:@"/%@", part];
    if (isSymlinkPath(rooted(root, cur))) return NO;
  }
  return YES;
}

static void stripXattrs(const char *path)
{
  ssize_t listLen = listxattr(path, NULL, 0, XATTR_NOFOLLOW);
  if (listLen <= 0) return;
  char *names = (char *)malloc((size_t)listLen);
  if (!names) return;
  ssize_t got = listxattr(path, names, (size_t)listLen, XATTR_NOFOLLOW);
  for (ssize_t off = 0; off < got;) {
    const char *name = names + off;
    removexattr(path, name, XATTR_NOFOLLOW);
    off += (ssize_t)strlen(name) + 1;
  }
  free(names);
}

static BOOL makeDirWithMode(NSString *path, mode_t mode, BOOL setRootOwner)
{
  const char *p = path.fileSystemRepresentation;
  struct stat st;
  if (lstat(p, &st) == 0) {
    if (!S_ISDIR(st.st_mode)) return NO;
  } else if (mkdir(p, mode) != 0 && errno != EEXIST) {
    return NO;
  }
  if (chmod(p, mode) != 0) return NO;
  if (setRootOwner && chown(p, 0, 0) != 0) return NO;
  stripXattrs(p);
  return YES;
}

static BOOL writeFileAtomic(NSString *path, NSData *data, mode_t mode, BOOL setRootOwner)
{
  NSString *tmp = [NSString stringWithFormat:@"%@.piano-new.%d", path, getpid()];
  const char *tp = tmp.fileSystemRepresentation;
  unlink(tp);
  int fd = open(tp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, mode);
  if (fd < 0) return NO;
  const uint8_t *buf = (const uint8_t *)data.bytes;
  size_t left = data.length;
  while (left > 0) {
    ssize_t n = write(fd, buf, left);
    if (n <= 0) {
      if (errno == EINTR) continue;
      close(fd);
      unlink(tp);
      return NO;
    }
    buf += n;
    left -= (size_t)n;
  }
  if (fchmod(fd, mode) != 0 || (setRootOwner && fchown(fd, 0, 0) != 0) || fsync(fd) != 0) {
    close(fd);
    unlink(tp);
    return NO;
  }
  close(fd);
  stripXattrs(tp);
  if (rename(tp, path.fileSystemRepresentation) != 0) {
    unlink(tp);
    return NO;
  }
  return YES;
}

// Collect all regular files inside bundleDir as {relativePosixPath: NSData}. Returns nil on symlink or error.
static NSDictionary<NSString *, NSData *> *collectBundleFiles(NSString *bundleDir, NSMutableArray<NSString *> *outDirs)
{
  NSFileManager *fm = NSFileManager.defaultManager;
  struct stat st;
  if (lstat(bundleDir.fileSystemRepresentation, &st) != 0 || !S_ISDIR(st.st_mode)) return nil;
  NSDirectoryEnumerator<NSString *> *en = [fm enumeratorAtPath:bundleDir];
  if (!en) return nil;
  NSMutableDictionary<NSString *, NSData *> *files = [NSMutableDictionary dictionary];
  for (NSString *rel in en) {
    NSString *full = [bundleDir stringByAppendingPathComponent:rel];
    if (lstat(full.fileSystemRepresentation, &st) != 0 || S_ISLNK(st.st_mode)) return nil;
    if (S_ISDIR(st.st_mode)) {
      if (outDirs) [outDirs addObject:rel];
    } else if (S_ISREG(st.st_mode)) {
      NSData *d = [NSData dataWithContentsOfFile:full];
      if (!d) return nil;
      files[rel] = d;
    } else {
      return nil;
    }
  }
  return files;
}

static void removeStagedUuidTree(NSString *uuidDir)
{
  struct stat st;
  if (lstat(uuidDir.fileSystemRepresentation, &st) != 0 || S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) return;
  NSMutableArray<NSString *> *dirs = [NSMutableArray array];
  NSDictionary<NSString *, NSData *> *files = collectBundleFiles(uuidDir, dirs);
  if (!files) return;
  for (NSString *rel in files) unlink([uuidDir stringByAppendingPathComponent:rel].fileSystemRepresentation);
  NSArray<NSString *> *sorted = [dirs sortedArrayUsingComparator:^NSComparisonResult(NSString *a, NSString *b) {
    return a.length > b.length ? NSOrderedAscending : (a.length < b.length ? NSOrderedDescending : [a compare:b]);
  }];
  for (NSString *rel in sorted) rmdir([uuidDir stringByAppendingPathComponent:rel].fileSystemRepresentation);
  rmdir(uuidDir.fileSystemRepresentation);
}

static NSString *liveBootUuid(void)
{
  char buf[64] = {};
  size_t len = sizeof(buf) - 1;
  if (sysctlbyname("kern.bootsessionuuid", buf, &len, NULL, 0) != 0 || len == 0) return nil;
  buf[len] = '\0';
  NSString *s = [[NSString stringWithUTF8String:buf] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
  return s.length == 36 ? s.uppercaseString : nil;
}

static void signalExactExecutable(const char *execPath, int sig, BOOL waitExit)
{
  int count = proc_listallpids(NULL, 0);
  if (count <= 0) return;
  size_t cap = (size_t)count + 32;
  pid_t *pids = (pid_t *)calloc(cap, sizeof(pid_t));
  if (!pids) return;
  int got = proc_listallpids(pids, (int)(cap * sizeof(pid_t)));
  pid_t selfPid = getpid();
  for (int i = 0; i < got; ++i) {
    pid_t pid = pids[i];
    if (pid <= 1 || pid == selfPid) continue;
    char path[PROC_PIDPATHINFO_MAXSIZE] = {};
    if (proc_pidpath(pid, path, sizeof(path)) <= 0) continue;
    if (strcmp(path, execPath) != 0) continue;
    if (kill(pid, sig) == 0 && waitExit) {
      for (int w = 0; w < 50; ++w) {
        if (kill(pid, 0) != 0 && errno == ESRCH) break;
        usleep(10000);
      }
    }
  }
  free(pids);
}

@interface SysextWakeDelegate : NSObject <OSSystemExtensionRequestDelegate>
@property(atomic) BOOL done;
@end

@implementation SysextWakeDelegate
- (OSSystemExtensionReplacementAction)request:(OSSystemExtensionRequest *)request
                  actionForReplacingExtension:(OSSystemExtensionProperties *)existing
                                withExtension:(OSSystemExtensionProperties *)ext
{
  (void)request;
  (void)existing;
  (void)ext;
  return OSSystemExtensionReplacementActionReplace;
}
- (void)requestNeedsUserApproval:(OSSystemExtensionRequest *)request { (void)request; self.done = YES; }
- (void)request:(OSSystemExtensionRequest *)request didFinishWithResult:(OSSystemExtensionRequestResult)result
{
  (void)request;
  (void)result;
  self.done = YES;
}
- (void)request:(OSSystemExtensionRequest *)request didFailWithError:(NSError *)error
{
  (void)request;
  (void)error;
  self.done = YES;
}
- (void)request:(OSSystemExtensionRequest *)request foundProperties:(NSArray<OSSystemExtensionProperties *> *)properties
{
  (void)request;
  (void)properties;
  self.done = YES;
}
@end

static void wakeSysextd(void)
{
  SysextWakeDelegate *delegate = [[SysextWakeDelegate alloc] init];
  OSSystemExtensionRequest *req = [OSSystemExtensionRequest propertiesRequestForExtension:kExtId
                                                                                    queue:dispatch_get_main_queue()];
  req.delegate = delegate;
  [OSSystemExtensionManager.sharedManager submitRequest:req];
  NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:5.0];
  while (!delegate.done && [deadline timeIntervalSinceNow] > 0)
    [[NSRunLoop mainRunLoop] runMode:NSDefaultRunLoopMode beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.1]];
}

static BOOL checkEntryMatches(NSDictionary *entry, NSString *uid, NSString *team, NSString *extCdhash,
                              NSString *shortVer, NSString *bundleVer, NSString *stagedAbsPath)
{
  if (![entry isKindOfClass:NSDictionary.class]) return NO;
  if (![entry[@"identifier"] isEqual:kExtId]) return NO;
  if (![entry[@"state"] isEqual:@"activated_enabled"]) return NO;
  if (![entry[@"uniqueID"] isEqual:uid]) return NO;
  if (![entry[@"teamID"] isEqual:team]) return NO;
  if (![entry[@"originPath"] isEqual:kOriginPath]) return NO;
  NSDictionary *ver = entry[@"bundleVersion"];
  if (![ver isKindOfClass:NSDictionary.class] ||
      ![ver[@"CFBundleShortVersionString"] isEqual:shortVer] ||
      ![ver[@"CFBundleVersion"] isEqual:bundleVer]) return NO;
  NSDictionary *url = entry[@"stagedBundleURL"];
  NSString *wantA = [NSString stringWithFormat:@"file://%@", stagedAbsPath];
  NSString *wantB = [wantA stringByAppendingString:@"/"];
  if (![url isKindOfClass:NSDictionary.class] ||
      (![url[@"relative"] isEqual:wantA] && ![url[@"relative"] isEqual:wantB])) return NO;
  NSDictionary *hashes = entry[@"stagedCdhashes"];
  if (![hashes isKindOfClass:NSDictionary.class] || hashes.count != 1 || ![hashes[extCdhash] isKindOfClass:NSDictionary.class])
    return NO;
  if (entry[@"stagedCdhash"] && ![entry[@"stagedCdhash"] isEqual:extCdhash]) return NO;
  if (![entry[@"additionalLaunchdPlistEntries"] isKindOfClass:NSData.class]) return NO;
  return YES;
}

int main(int argc, const char *argv[])
{
  @autoreleasepool {
    NSString *root = @"";
    const char *envRoot = getenv("PIANO_CAMERA_ACTIVATE_ROOT");
    if (envRoot && envRoot[0]) root = [NSString stringWithUTF8String:envRoot];
    BOOL checkOnly = NO;
    BOOL noDaemons = NO;
    for (int i = 1; i < argc; ++i) {
      if (!strcmp(argv[i], "--check")) {
        checkOnly = YES;
      } else if (!strcmp(argv[i], "--no-daemons")) {
        noDaemons = YES;
      } else if (!strcmp(argv[i], "--root") && i + 1 < argc) {
        root = [NSString stringWithUTF8String:argv[++i]];
      } else {
        fprintf(stderr, "usage: piano-camera-activate [--check] [--root DIR] [--no-daemons]\n");
        return 2;
      }
    }
    while (root.length > 1 && [root hasSuffix:@"/"]) root = [root substringToIndex:root.length - 1];
    if ([root isEqualToString:@"/"]) root = @"";
    const BOOL liveSystem = (root.length == 0) && !noDaemons && (geteuid() == 0);
    const BOOL setRootOwner = (root.length == 0) && (geteuid() == 0);

    if (!checkOnly && [NSFileManager.defaultManager fileExistsAtPath:rooted(root, kKillSwitch)]) {
      puts("piano-camera-activate: skipped (kill switch present)");
      return 0;
    }

    NSString *hostBinPath = rooted(root, [kAppPath stringByAppendingString:@"/Contents/MacOS/PianoCamera"]);
    NSString *originDir = rooted(root, kOriginPath);
    NSString *extBinRel = [NSString stringWithFormat:@"Contents/MacOS/%@", kExtId];
    if (![NSFileManager.defaultManager fileExistsAtPath:hostBinPath] ||
        ![NSFileManager.defaultManager fileExistsAtPath:originDir]) {
      puts("piano-camera-activate: PianoCamera.app not installed; nothing to stage");
      return 0;
    }
    if (!ensureSafeParents(root, kOriginPath) || !ensureSafeParents(root, kSysextRoot)) {
      fprintf(stderr, "piano-camera-activate: refused symlink in camera or SystemExtensions path\n");
      return 1;
    }

    NSData *hostData = [NSData dataWithContentsOfFile:hostBinPath];
    NSMutableArray<NSString *> *bundleDirs = [NSMutableArray array];
    NSDictionary<NSString *, NSData *> *originFiles = collectBundleFiles(originDir, bundleDirs);
    NSData *extData = originFiles[extBinRel];
    NSData *infoData = originFiles[@"Contents/Info.plist"];
    if (!hostData || !originFiles || !extData || !infoData) {
      fprintf(stderr, "piano-camera-activate: incomplete PianoCamera.app or extension bundle\n");
      return 1;
    }

    NSString *hostCdhash = nil, *hostTeam = nil, *extCdhash = nil, *extTeam = nil;
    if (!parseMachoSignature(hostData, &hostCdhash, &hostTeam) ||
        !parseMachoSignature(extData, &extCdhash, &extTeam) ||
        ![hostTeam isEqualToString:extTeam]) {
      fprintf(stderr, "piano-camera-activate: invalid or mismatched Mach-O code signatures\n");
      return 1;
    }

    NSDictionary *info = [NSPropertyListSerialization propertyListWithData:infoData options:0 format:NULL error:NULL];
    if (![info isKindOfClass:NSDictionary.class]) {
      fprintf(stderr, "piano-camera-activate: invalid extension Info.plist\n");
      return 1;
    }
    NSString *shortVer = info[@"CFBundleShortVersionString"];
    NSString *bundleVer = info[@"CFBundleVersion"];
    NSString *execName = info[@"CFBundleExecutable"] ?: kExtId;
    NSDictionary *cmio = info[@"CMIOExtension"];
    NSString *service = [cmio isKindOfClass:NSDictionary.class] ? cmio[@"CMIOExtensionMachServiceName"] : nil;
    NSString *expectedService = extTeam.length ? [NSString stringWithFormat:@"%@.%@.service", extTeam, kExtId]
                                               : [NSString stringWithFormat:@"%@.service", kExtId];
    if (![shortVer isKindOfClass:NSString.class] || !shortVer.length ||
        ![bundleVer isKindOfClass:NSString.class] || !bundleVer.length ||
        ![execName isEqualToString:kExtId] ||
        ![service isKindOfClass:NSString.class] || ![service isEqualToString:expectedService]) {
      fprintf(stderr, "piano-camera-activate: extension metadata or Mach service contract mismatch\n");
      return 1;
    }

    // An empty string is a team with an empty name to sysextd: the extension runs, but Piano Camera, a client without a team, is told
    // that there is none ("made properties array, count: 0"), shows no camera and offers to activate it (W-515).
    NSString *dbTeam = extTeam.length ? extTeam : kNoTeam;
    NSString *uid = computeStagedUuid(extCdhash, hostCdhash);
    NSString *stagedAbsPath = [NSString stringWithFormat:@"%@/%@/%@", kSysextRoot, uid, kExtName];
    NSString *stagedDiskDir = rooted(root, stagedAbsPath);
    NSString *dbDiskPath = rooted(root, [kSysextRoot stringByAppendingString:@"/db.plist"]);
    if (isSymlinkPath(dbDiskPath) || isSymlinkPath(rooted(root, [kSysextRoot stringByAppendingString:@"/.staging"]))) {
      fprintf(stderr, "piano-camera-activate: refused symlink in /Library/SystemExtensions\n");
      return 1;
    }

    NSDictionary *existingDb = nil;
    if ([NSFileManager.defaultManager fileExistsAtPath:dbDiskPath]) {
      NSData *dbData = [NSData dataWithContentsOfFile:dbDiskPath];
      if (dbData) existingDb = [NSPropertyListSerialization propertyListWithData:dbData options:0 format:NULL error:NULL];
    }

    BOOL dbMatches = NO;
    if ([existingDb isKindOfClass:NSDictionary.class] && [existingDb[@"version"] isEqual:@1] &&
        [existingDb[@"extensions"] isKindOfClass:NSArray.class]) {
      for (id item in (NSArray *)existingDb[@"extensions"]) {
        if ([item isKindOfClass:NSDictionary.class] && [item[@"identifier"] isEqual:kExtId]) {
          dbMatches = checkEntryMatches(item, uid, dbTeam, extCdhash, shortVer, bundleVer, stagedAbsPath);
          break;
        }
      }
    }

    NSDictionary<NSString *, NSData *> *stagedFiles = collectBundleFiles(stagedDiskDir, nil);
    BOOL filesMatch = stagedFiles && [stagedFiles isEqualToDictionary:originFiles];
    if (filesMatch) {
      struct stat st;
      NSString *stagedExec = [stagedDiskDir stringByAppendingPathComponent:extBinRel];
      if (lstat(stagedExec.fileSystemRepresentation, &st) != 0 || (st.st_mode & 0777) != 0755 ||
          (setRootOwner && (st.st_uid != 0 || st.st_gid != 0))) {
        filesMatch = NO;
      }
    }

    if (checkOnly) {
      if (dbMatches && filesMatch) {
        printf("piano-camera-activate: ready (%s %s/%s adhoc=%d)\n",
               kExtId.UTF8String, shortVer.UTF8String, bundleVer.UTF8String, extTeam.length == 0);
        return 0;
      }
      fprintf(stderr, "piano-camera-activate: not pre-trusted (db=%d staged=%d)\n", dbMatches, filesMatch);
      return 1;
    }

    if (dbMatches && filesMatch) {
      if (liveSystem) {
        NSString *boot = liveBootUuid();
        NSString *recordedBoot = [existingDb[@"bootUUID"] isKindOfClass:NSString.class] ? existingDb[@"bootUUID"] : @"";
        if (!boot || ![recordedBoot.uppercaseString isEqualToString:boot]) wakeSysextd();
      }
      printf("piano-camera-activate: already active (%s %s/%s adhoc=%d)\n",
             kExtId.UTF8String, shortVer.UTF8String, bundleVer.UTF8String, extTeam.length == 0);
      return 0;
    }

    // Stage /Library/SystemExtensions/<UUID>/com.unixnu.PianoCamera.Extension.systemextension via .staging.
    NSString *libDir = rooted(root, @"/Library");
    NSString *sysRootDir = rooted(root, kSysextRoot);
    NSString *stagingDir = [sysRootDir stringByAppendingPathComponent:@".staging"];
    if (!makeDirWithMode(libDir, 0755, NO) ||
        !makeDirWithMode(sysRootDir, 0755, setRootOwner) ||
        !makeDirWithMode(stagingDir, 0700, setRootOwner)) {
      fprintf(stderr, "piano-camera-activate: failed to prepare /Library/SystemExtensions directories\n");
      return 1;
    }

    NSString *tmpUuidDir = [stagingDir stringByAppendingPathComponent:[NSString stringWithFormat:@"%@.%d", uid, getpid()]];
    removeStagedUuidTree(tmpUuidDir);
    NSString *tmpBundleDir = [tmpUuidDir stringByAppendingPathComponent:kExtName];
    if (!makeDirWithMode(tmpUuidDir, 0755, setRootOwner) ||
        !makeDirWithMode(tmpBundleDir, 0755, setRootOwner)) {
      fprintf(stderr, "piano-camera-activate: failed to create temporary staging bundle\n");
      return 1;
    }
    NSArray<NSString *> *sortedDirs = [bundleDirs sortedArrayUsingSelector:@selector(compare:)];
    for (NSString *relDir in sortedDirs) {
      if (!makeDirWithMode([tmpBundleDir stringByAppendingPathComponent:relDir], 0755, setRootOwner)) {
        removeStagedUuidTree(tmpUuidDir);
        fprintf(stderr, "piano-camera-activate: failed to stage bundle subdirectory\n");
        return 1;
      }
    }
    for (NSString *relFile in originFiles) {
      const mode_t mode = [relFile isEqualToString:extBinRel] ? 0755 : 0644;
      if (!writeFileAtomic([tmpBundleDir stringByAppendingPathComponent:relFile], originFiles[relFile], mode, setRootOwner)) {
        removeStagedUuidTree(tmpUuidDir);
        fprintf(stderr, "piano-camera-activate: failed to stage bundle file\n");
        return 1;
      }
    }

    NSString *finalUuidDir = [sysRootDir stringByAppendingPathComponent:uid];
    if (isSymlinkPath(finalUuidDir)) {
      removeStagedUuidTree(tmpUuidDir);
      fprintf(stderr, "piano-camera-activate: refused symlink staging UUID directory\n");
      return 1;
    }
    removeStagedUuidTree(finalUuidDir);
    if (rename(tmpUuidDir.fileSystemRepresentation, finalUuidDir.fileSystemRepresentation) != 0) {
      removeStagedUuidTree(tmpUuidDir);
      fprintf(stderr, "piano-camera-activate: failed to publish staged bundle\n");
      return 1;
    }

    NSDictionary *extras = @{
      @"LaunchEvents": @{
        @"com.apple.cmio.registerassistantservice.system-extensions.matching": @{
          kExtId: @{@"CMIOExtensionBundleIdentifier": kExtId}
        }
      },
      @"ProcessType": @"Interactive",
      @"MachServices": @{expectedService: @YES},
    };
    NSError *archErr = nil;
    NSData *archivedExtras = [NSKeyedArchiver archivedDataWithRootObject:extras requiringSecureCoding:YES error:&archErr];
    if (!archivedExtras) {
      fprintf(stderr, "piano-camera-activate: failed to archive CMIO launch entries\n");
      return 1;
    }

    NSDictionary *newEntry = @{
      @"uniqueID": uid,
      @"teamID": dbTeam,
      @"identifier": kExtId,
      @"bundleVersion": @{
        @"CFBundleShortVersionString": shortVer,
        @"CFBundleVersion": bundleVer,
      },
      @"categories": @[@"com.apple.system_extension.cmio"],
      @"originPath": kOriginPath,
      @"container": @{@"bundlePath": kAppPath},
      @"stagedBundleURL": @{@"relative": [NSString stringWithFormat:@"file://%@/", stagedAbsPath]},
      @"stagedCdhashes": @{extCdhash: @{@"cputype": @16777228, @"cpusubtype": @0}},
      @"stagedCdhash": extCdhash,
      @"state": @"activated_enabled",
      @"references": @[@{
        @"appRef": [NSString stringWithFormat:@"file://%@/", kAppPath],
        @"teamID": dbTeam,
        @"appIdentifier": kHostId,
      }],
      @"additionalLaunchdPlistEntries": archivedExtras,
    };

    // Stop sysextd by exact executable path before replacing db.plist so it cannot flush stale in-memory state over ours.
    if (liveSystem) signalExactExecutable(kSysextdPath, SIGKILL, YES);

    NSMutableArray *mergedExtensions = [NSMutableArray array];
    NSMutableArray<NSString *> *staleUuids = [NSMutableArray array];
    BOOL devMode = NO;
    NSArray *policies = @[];
    if ([existingDb isKindOfClass:NSDictionary.class]) {
      if ([existingDb[@"developerMode"] isKindOfClass:NSNumber.class])
        devMode = [existingDb[@"developerMode"] boolValue];
      if ([existingDb[@"extensionPolicies"] isKindOfClass:NSArray.class])
        policies = existingDb[@"extensionPolicies"];
      if ([existingDb[@"extensions"] isKindOfClass:NSArray.class]) {
        for (id item in (NSArray *)existingDb[@"extensions"]) {
          if (![item isKindOfClass:NSDictionary.class]) continue;
          if ([item[@"identifier"] isEqual:kExtId]) {
            NSString *oldUid = item[@"uniqueID"];
            if ([oldUid isKindOfClass:NSString.class] && oldUid.length == 36 && ![oldUid isEqualToString:uid])
              [staleUuids addObject:oldUid];
          } else {
            [mergedExtensions addObject:item];
          }
        }
      }
    }
    [mergedExtensions addObject:newEntry];

    NSDictionary *newDb = @{
      @"version": @1,
      @"developerMode": @(devMode),
      @"extensionPolicies": policies,
      @"bootUUID": kZeroBootUuid,
      @"extensions": mergedExtensions,
    };
    NSData *xmlDb = [NSPropertyListSerialization dataWithPropertyList:newDb
                                                               format:NSPropertyListXMLFormat_v1_0
                                                              options:0
                                                                error:NULL];
    if (!xmlDb || !writeFileAtomic(dbDiskPath, xmlDb, 0644, setRootOwner)) {
      fprintf(stderr, "piano-camera-activate: failed to write /Library/SystemExtensions/db.plist\n");
      return 1;
    }

    for (NSString *oldUid in staleUuids) {
      if ([oldUid rangeOfString:@"/"].location == NSNotFound && ![oldUid hasPrefix:@"."])
        removeStagedUuidTree([sysRootDir stringByAppendingPathComponent:oldUid]);
    }

    if (liveSystem) {
      wakeSysextd();
      signalExactExecutable(kCmioAssistantPath, SIGTERM, NO);
    }

    printf("piano-camera-activate: seeded activated_enabled (%s %s/%s adhoc=%d)\n",
           kExtId.UTF8String, shortVer.UTF8String, bundleVer.UTF8String, extTeam.length == 0);
    return 0;
  }
}
