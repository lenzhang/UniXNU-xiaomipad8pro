// SPDX-License-Identifier: GPL-2.0-or-later
// piano-wifi-join: gets the owner's network, from a root-only file, joined once per boot (docs/drivers/wifi.md §13.2).
//
//   /usr/local/libexec/piano-wifi-join [FILE]      (FILE defaults to /private/var/db/piano-wifi/profile)
//
// Run as root at boot by piano-airportd-kick, after airportd's adoption. The file is the owner's and stays on the tablet: it must
// be a regular file owned by root with no group or other permission bits (like an ssh key), in a directory owned by root with
// none either; anything else is refused without reading it. Its lines, `key=value`, value to the end of the line:
//   ssid=NAME            the network's name, 1 to 32 bytes, as it is (no quoting)
//   security=open        or wpa2-psk
//   psk=PASSPHRASE       for wpa2-psk: 8 to 63 printable characters, or 64 hex digits
//   bssid=aa:bb:cc:dd:ee:ff   optional: the access point to prefer
//   mac=02:..:..:..:..:..     optional: the station's own address (locally administered)
// The network is made one of macOS's saved ones, which airportd joins by itself. If it does not, CoreWLAN is asked for the
// association. BootJoin.h decides what comes when: a service that is late is waited for, not given up on.
// Every call that may block (CoreWLAN, CoreLocation, the keychain) runs in a child of its own with an alarm, so none of them can
// hold the join up, and an answer that comes after its child has ended reaches nobody.
#import <Foundation/Foundation.h>
#import <CoreWLAN/CoreWLAN.h>
#import <IOKit/IOKitLib.h>
#import <Security/Security.h>
#import <CoreLocation/CoreLocation.h>
#include "BootJoin.h"
#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "../../../package/PianoWifi/WifiProfile.h"

static void timeline(const char *format, ...)
{
  char event[160];
  va_list args;
  va_start(args, format);
  vsnprintf(event, sizeof event, format, args);
  va_end(args);
  const int saved_errno = errno;
  fprintf(stdout, "PianoWifiBootJoinTimelineV1: time=%lld pid=%d %s\n",
          (long long)time(NULL), getpid(), event);
  fflush(stdout);
  errno = saved_errno;
}

static int finish(int status, const char *stage)
{
  timeline("exit status=%d stage=%s", status, stage);
  return status;
}

static void wipe(void *p, size_t n)
{
  volatile unsigned char *at = (volatile unsigned char *)p;
  while (n--) *at++ = 0;
}

// The file's permissions, checked on the open descriptor and on its directory before a byte is read.
static int safe_open(const char *path)
{
  char dir[1024];
  const size_t len = strlen(path);
  if (len >= sizeof dir) return -1;
  memcpy(dir, path, len + 1);
  char *slash = strrchr(dir, '/');
  if (!slash || slash == dir) return -1;
  *slash = 0;
  struct stat ds;
  if (lstat(dir, &ds) != 0) return errno == ENOENT ? -2 : -1;
  if (!S_ISDIR(ds.st_mode) || ds.st_uid != 0 || (ds.st_mode & 077)) {
    fprintf(stderr, "piano-wifi-join: the profile's directory must be root's with mode 700; not read\n");
    return -1;
  }
  const int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) return errno == ENOENT ? -2 : -1;
  struct stat fs;
  if (fstat(fd, &fs) != 0 || !S_ISREG(fs.st_mode) || fs.st_uid != 0 || (fs.st_mode & 077) || fs.st_size > 4096) {
    fprintf(stderr, "piano-wifi-join: the profile must be a regular file of root's with mode 600, at most 4 KiB; not read\n");
    close(fd);
    return -1;
  }
  return fd;
}

// How long one child may take. An expired one is started again; the join itself has no deadline.
enum { ProvisionDeadline = 25, QueryDeadline = 8, AttemptDeadline = 120 };
static const char kick_receipt[] = "/var/run/piano-airportd-kick";
extern char **environ;

static int native_boot(void)
{
  int value;
  size_t size = sizeof value;
  if (sysctlbyname("machdep.piano_wifi_native_boot", &value, &size, NULL, 0) || size != sizeof value)
    return -1;
  return value == 1;
}

static int kick_completed(const char *path, const char *boot)
{
  int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) return 0;
  struct stat st;
  char body[64];
  ssize_t length = -1;
  if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == 0 && !(st.st_mode & 077))
    length = read(fd, body, sizeof body);
  close(fd);
  size_t expected = strlen(boot);
  return expected > 0 && expected < sizeof body && length == (ssize_t)expected + 1 &&
         body[expected] == '\n' && !memcmp(body, boot, expected);
}

static int boot_uuid(char *boot, size_t size)
{
  return !sysctlbyname("kern.bootsessionuuid", boot, &size, NULL, 0) && size == 37 && boot[36] == '\0';
}

// Native CoreWLAN writer used by networksetup on 27.3. The native forms are
// used only for readback, so identifier encoding and security normalization
// stay in CoreWiFi.
extern OSStatus CWAddNetworkProfile(CWNetworkProfile *, SFAuthorization *);
extern OSStatus SecTrustedApplicationCreateApplicationGroup(
    const char *, SecCertificateRef, SecTrustedApplicationRef *);
@interface CWFNetworkProfile : NSObject
@property (readonly) NSData *SSID;
@property (readonly) uint64_t supportedSecurityTypes;
@property (readonly, getter=isSystemMode) BOOL systemMode;
@property (readonly, getter=isAutoJoinDisabled) BOOL autoJoinDisabled;
@property (readonly) NSDate *networkDisabledUntilDate;
@property (readonly) NSString *identifier;
- (instancetype)initWithExternalForm:(NSDictionary *)form;
@end
@interface CWNetworkProfile (PianoNativeProfile)
- (CWFNetworkProfile *)coreWiFiNetworkProfile;
@end
@interface CWFKeyValueStore : NSObject
- (instancetype)initWithType:(NSInteger)type identifier:(NSString *)identifier;
- (void)activate;
- (NSDictionary *)dictionaryRepresentation;
@end

enum known_profile { KnownUnavailable, KnownAbsent, KnownMatches, KnownPreserve };

static enum known_profile known_profile_state(NSDictionary *records, NSData *ssid, uint64_t mask, BOOL exact)
{
  if (!records) return KnownUnavailable;
  NSUInteger count = 0;
  BOOL matches = NO;
  Class type = NSClassFromString(@"CWFNetworkProfile");
  if (!type) return KnownUnavailable;
  for (NSString *key in records) {
    if (![key hasPrefix:@"wifi.network.ssid."] || ![records[key] isKindOfClass:NSDictionary.class]) continue;
    CWFNetworkProfile *profile = [[type alloc] initWithExternalForm:records[key]];
    if (![profile.SSID isEqualToData:ssid]) continue;
    ++count;
    const uint64_t security = profile.supportedSecurityTypes;
    matches = [profile.identifier isEqualToString:key] && profile.isSystemMode && !profile.isAutoJoinDisabled &&
              [profile.networkDisabledUntilDate timeIntervalSinceNow] <= 0 &&
              (exact ? security == mask : (security & mask) == mask);
  }
  return !count ? KnownAbsent : count == 1 && matches ? KnownMatches : KnownPreserve;
}

static CWFKeyValueStore *known_store(void)
{
  CWFKeyValueStore *store = [[NSClassFromString(@"CWFKeyValueStore") alloc]
      initWithType:1 identifier:@"com.apple.wifi.known-networks"];
  [store activate];
  return store;
}

// Create only. A preexisting owner credential, including one appearing
// between lookup and creation, stays untouched.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static OSStatus add_system_credential(SecKeychainRef keychain, NSData *ssid, NSData *password)
{
  const char *applications[] = {NULL, "/usr/libexec/airportd"};
  NSMutableArray *trusted = [NSMutableArray array];
  for (unsigned i = 0; i < sizeof applications / sizeof applications[0]; ++i) {
    SecTrustedApplicationRef app = NULL;
    OSStatus status = SecTrustedApplicationCreateFromPath(applications[i], &app);
    if (status != errSecSuccess) return status;
    [trusted addObject:CFBridgingRelease(app)];
  }
  SecTrustedApplicationRef group = NULL;
  OSStatus status = SecTrustedApplicationCreateApplicationGroup("AirPort", NULL, &group);
  if (status != errSecSuccess) return status;
  [trusted addObject:CFBridgingRelease(group)];
  SecAccessRef access = NULL;
  status = SecAccessCreate(CFSTR("AirPort"), (__bridge CFArrayRef)trusted, &access);
  if (status != errSecSuccess) return status;
  const char service[] = "AirPort", kind[] = "AirPort network password";
  SecKeychainAttribute attributes[] = {
    { kSecServiceItemAttr, sizeof service - 1, (void *)service },
    { kSecAccountItemAttr, (UInt32)ssid.length, (void *)ssid.bytes },
    { kSecLabelItemAttr, (UInt32)ssid.length, (void *)ssid.bytes },
    { kSecDescriptionItemAttr, sizeof kind - 1, (void *)kind }
  };
  SecKeychainAttributeList list = { sizeof attributes / sizeof attributes[0], attributes };
  status = SecKeychainItemCreateFromContent(kSecGenericPasswordItemClass, &list, (UInt32)password.length,
                                           password.bytes, keychain, access, NULL);
  CFRelease(access);
  return status;
}

static enum saved_profile ensure_system_credential(NSData *ssid, NSString *password)
{
  if (SecKeychainSetUserInteractionAllowed(false) != errSecSuccess) return SavedUnavailable;
  SecKeychainRef keychain = NULL;
  if (SecKeychainOpen("/Library/Keychains/System.keychain", &keychain) != errSecSuccess) return SavedUnavailable;
  OSStatus status = SecKeychainUnlock(keychain, 0, NULL, false);
  NSString *stored = nil;
  if (status == errSecSuccess) status = CWKeychainFindWiFiPassword(kCWKeychainDomainSystem, ssid, &stored);
  if (status == errSecItemNotFound) {
    status = add_system_credential(keychain, ssid, [password dataUsingEncoding:NSUTF8StringEncoding]);
    if (status == errSecSuccess || status == errSecDuplicateItem)
      status = CWKeychainFindWiFiPassword(kCWKeychainDomainSystem, ssid, &stored);
  }
  CFRelease(keychain);
  if (status != errSecSuccess) return SavedUnavailable;
  return [stored isEqualToString:password] ? SavedReady : SavedPreserved;
}
#pragma clang diagnostic pop

static enum saved_profile provision(const struct piano_wifi_profile *p)
{
  NSData *ssid = [NSData dataWithBytes:p->ssid length:p->ssid_len];
  CWMutableNetworkProfile *profile = [CWMutableNetworkProfile networkProfile];
  profile.ssidData = ssid;
  profile.security = p->psk_len ? kCWSecurityWPA2Personal : kCWSecurityNone;
  CWFNetworkProfile *native = [profile coreWiFiNetworkProfile];
  const uint64_t submitted = native.supportedSecurityTypes;
  const uint64_t compatible = p->psk_len ? 0x10 : submitted; // native WPA2 support
  if (![native.SSID isEqualToData:ssid] || !compatible || (submitted & compatible) != compatible)
    return SavedUnavailable;

  CWFKeyValueStore *store = known_store();
  enum known_profile known = known_profile_state([store dictionaryRepresentation], ssid, compatible, NO);
  if (known == KnownUnavailable) return SavedUnavailable;
  if (known == KnownPreserve) {
    timeline("native known=preserved");
    return SavedPreserved;
  }
  if (p->psk_len) {
    NSString *password = [[NSString alloc] initWithBytes:p->psk length:p->psk_len encoding:NSUTF8StringEncoding];
    const enum saved_profile credential = ensure_system_credential(ssid, password);
    timeline("native system_credential=%s", credential == SavedReady ? "verified" :
             credential == SavedPreserved ? "preserved" : "unavailable");
    if (credential != SavedReady) return credential;
  } else {
    timeline("native system_credential=not-required");
  }
  if (known == KnownMatches) {
    timeline("native known=existing-verified");
    return SavedReady;
  }
  if (CWAddNetworkProfile(profile, nil) != errSecSuccess) {
    timeline("native known=add-failed");
    return SavedUnavailable;
  }
  store = known_store();
  for (unsigned attempt = 0; attempt < 8; ++attempt) {
    if (known_profile_state([store dictionaryRepresentation], ssid, submitted, YES) == KnownMatches) {
      timeline("native known=added-verified");
      return SavedReady;
    }
    if (attempt < 7) sleep(1);
  }
  timeline("native known=readback-failed");
  return SavedUnavailable;
}

// The parent sends a validated regular file via stdin; read directly so
// stdio does not keep an extra copy of the secret.
static const char *read_profile(int fd, struct piano_wifi_profile *p)
{
  uint8_t bytes[4097];
  size_t length = 0;
  ssize_t n;
  do {
    n = read(fd, bytes + length, sizeof bytes - length);
    if (n > 0) length += (size_t)n;
  } while (length < sizeof bytes && (n > 0 || (n < 0 && errno == EINTR)));
  const char *problem = !length ? "it is empty" : length == sizeof bytes ? "it is too long" : n < 0 ? "it cannot be read" :
                        piano_wifi_profile_parse(bytes, (uint32_t)length, p);
  wipe(bytes, sizeof bytes);
  return problem;
}

static int provision_from_stdin(void)
{
  char boot[64];
  if (native_boot() != 1 || !boot_uuid(boot, sizeof boot) || !kick_completed(kick_receipt, boot))
    return SavedUnavailable;
  alarm(ProvisionDeadline);
  struct piano_wifi_profile p = {};
  int result = SavedUnavailable;
  if (!read_profile(STDIN_FILENO, &p)) {
    @autoreleasepool { result = provision(&p); }
  }
  piano_wifi_profile_wipe(&p);
  return result;
}

// Runs this program again for one call and returns its exit status, or -1 if it was ended by a signal (its alarm, or because
// `obsolete` found that nobody needs the answer any more).
static int run_child(char *const args[], int fd, int (*obsolete)(void *), void *context)
{
  posix_spawn_file_actions_t actions;
  if (posix_spawn_file_actions_init(&actions)) return -1;
  pid_t pid;
  int error = fd < 0 ? 0 : posix_spawn_file_actions_adddup2(&actions, fd, STDIN_FILENO);
  if (!error) error = posix_spawn(&pid, args[0], &actions, NULL, args, environ);
  posix_spawn_file_actions_destroy(&actions);
  if (error) return -1;
  int status;
  for (;;) {
    const pid_t waited = waitpid(pid, &status, obsolete ? WNOHANG : 0);
    if (waited == pid) return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    if (waited < 0 && errno != EINTR) return -1;
    if (waited) continue;
    if (obsolete(context)) {
      kill(pid, SIGKILL);
      obsolete = NULL;
    } else {
      usleep(250000);
    }
  }
}

// Does not run on while the tablet sleeps: airportd could not have joined in that time either.
static uint64_t awake_seconds(void)
{
  return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / NSEC_PER_SEC;
}

// airportd answers a non-entitled client's GET SSID only through a synchronous CoreLocation proxy. After boot locationd can die
// and respawn every ~3 s (EXC_ARM_PAC_FAIL, LOCATIOND-SSID.md), and that call then blocks for a random time. Before the first
// scan: one live locationd PID for LocationStableSeconds, and a CoreLocation query that returns.
static pid_t location_service_pid(void)
{
  const int estimated = proc_listallpids(NULL, 0);
  if (estimated <= 0) return 0;
  const int capacity = estimated + 64;
  pid_t *pids = calloc((size_t)capacity, sizeof *pids);
  if (!pids) return 0;
  const int count = proc_listallpids(pids, capacity * sizeof *pids);
  pid_t result = 0;
  for (int i = 0; i < count && count < capacity; ++i) {
    char name[64];
    if (pids[i] <= 0 || proc_name(pids[i], name, sizeof name) <= 0 || strcmp(name, "locationd")) continue;
    if (result) {
      result = 0;
      break;
    }
    result = pids[i];
  }
  free(pids);
  return result;
}

// Asks for the global switch only and never prompts. Without it macOS hides the names in a scan, which is the owner's choice:
// the saved network is still airportd's to join.
static int location_consent(void)
{
  alarm(QueryDeadline);
  @autoreleasepool {
    return [CLLocationManager locationServicesEnabled] ? ConsentGiven : ConsentWithheld;
  }
}

// USB networking can own en0. Resolve only the interface whose filter PianoWifi80211 registered. The number stands for that
// controller and that interface: a controller that restarts, or answers on another name, gives another one.
static NSString *answering_interface(uint64_t *instance, uint64_t *airportd)
{
  *instance = 0;
  if (airportd) *airportd = 0;
  io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoWifi80211"));
  if (!service) return nil;
  id value = CFBridgingRelease(IORegistryEntryCreateCFProperty(
      service, CFSTR("piano-wifi-apple80211-answering"), kCFAllocatorDefault, 0));
  id adopted = airportd ? CFBridgingRelease(IORegistryEntryCreateCFProperty(
      service, CFSTR("piano-wifi-airportd-adopted"), kCFAllocatorDefault, 0)) : nil;
  uint64_t entry = 0;
  const kern_return_t known = IORegistryEntryGetRegistryEntryID(service, &entry);
  IOObjectRelease(service);
  if (known != KERN_SUCCESS || ![value isKindOfClass:[NSString class]]) return nil;
  NSString *name = value;
  if (![name hasPrefix:@"en"] || name.length < 3) return nil;
  uint64_t unit = 0;
  for (NSUInteger i = 2; i < name.length; ++i) {
    unichar c = [name characterAtIndex:i];
    if (c < '0' || c > '9') return nil;
    unit = unit * 10 + (c - '0');
  }
  *instance = entry << 16 | (unit & 0xffff);
  if ([adopted isKindOfClass:[NSNumber class]]) *airportd = [adopted unsignedLongLongValue];
  return name;
}

// nil if the interface is not the one the caller means.
static CWInterface *wifi_interface(uint64_t instance)
{
  uint64_t now;
  NSString *name = answering_interface(&now, NULL);
  return name && now == instance ? [[CWWiFiClient sharedWiFiClient] interfaceWithName:name] : nil;
}

static int power_on(uint64_t instance)
{
  return wifi_interface(instance).powerOn;
}

// The newest accepted SET20. An unreadable one is an errno, ENOENT before the driver has registered.
static int accepted_join(uint32_t *generation)
{
  char line[256] = {};
  size_t n = sizeof line;
  *generation = 0;
  if (sysctlbyname(PIANO_WIFI_PROFILE_SYSCTL, line, &n, NULL, 0)) return errno;
  static const char prefix[] = "set (generation ";
  const char *digits = line + sizeof prefix - 1;
  if (!n || n > sizeof line || memchr(line, 0, n) != line + n - 1 ||
      strncmp(line, prefix, sizeof prefix - 1) || *digits < '0' || *digits > '9') return 0;
  char *end;
  errno = 0;
  const unsigned long value = strtoul(digits, &end, 10);
  const char *source = strstr(end, " source apple-set20");
  if (!errno && value <= UINT32_MAX && !strncmp(end, "): ", 3) && source && !strcmp(source, " source apple-set20"))
    *generation = (uint32_t)value;
  return 0;
}

// The accepted SET20 that is pending or joined now, 0 without one, -1 unreadable. A kernel without that receipt reports only the
// accepted one, which then counts as current unless it is the helper's own.
static int64_t current_join(uint32_t accepted, uint32_t own)
{
  uint64_t generation = 0;
  size_t size = sizeof generation;
  if (sysctlbyname(PIANO_WIFI_CURRENT_JOIN_SYSCTL, &generation, &size, NULL, 0) == 0)
    return size == sizeof generation && generation <= UINT32_MAX ? (int64_t)generation : -1;
  if (errno != ENOENT) return -1;
  return accepted == own ? 0 : (int64_t)accepted;
}

// Whether the association may still be asked for: the same interface, powered, and no request since `seen`.
static int attempt_problem(CWInterface *interface, uint64_t instance, uint32_t seen)
{
  uint64_t now;
  uint32_t accepted;
  if (!answering_interface(&now, NULL) || now != instance) return AttemptStale;
  if (!interface.powerOn) return AttemptPowerOff;
  if (accepted_join(&accepted) || (accepted && accepted != seen) || current_join(accepted, seen)) return AttemptStale;
  size_t size = 0;
  if (sysctlbyname(PIANO_WIFI_CURRENT_JOIN_SYSCTL, NULL, &size, NULL, 0) && errno == ENOENT && interface.ssidData.length)
    return AttemptNative;
  return 0;
}

static int association_result(NSError *error)
{
  if ([error.domain isEqualToString:CWErrorDomain]) {
    switch (error.code) {
      case kCWInvalidPMKErr: case kCWChallengeFailureErr: case kCWOperationNotPermittedErr: return AttemptRefused;
      case kCWTimeoutErr: case kCWSupplicantTimeoutErr: case kCWAPFullErr: return AttemptTimeout;
    }
  }
  return AttemptFailed;
}

static int attempt(const struct piano_wifi_profile *p, uint64_t instance, uint32_t seen)
{
  CWInterface *interface = wifi_interface(instance);
  if (!interface) return AttemptStale;
  int problem = attempt_problem(interface, instance, seen);
  if (problem) return problem;
  NSData *name = [NSData dataWithBytes:p->ssid length:p->ssid_len];
  NSError *error = nil;
  NSSet<CWNetwork *> *found = [interface scanForNetworksWithSSID:name error:&error];
  timeline("scan has_error=%d code=%ld candidates=%lu", error != nil, (long)error.code, (unsigned long)found.count);
  CWNetwork *match = nil;
  NSUInteger nameless = 0;
  for (CWNetwork *network in found) {
    if (!network.ssidData) ++nameless;
    if (![network.ssidData isEqualToData:name]) continue;
    if (p->flags & PianoWifiProfileBssid) {
      char bssid[18]; const uint8_t *b = p->bssid;
      snprintf(bssid, sizeof bssid, "%02x:%02x:%02x:%02x:%02x:%02x", b[0],b[1],b[2],b[3],b[4],b[5]);
      if (!network.bssid ||
          [network.bssid caseInsensitiveCompare:[NSString stringWithUTF8String:bssid]] != NSOrderedSame) continue;
    }
    match = network;
    break;
  }
  if (!match) return nameless && nameless == found.count ? AttemptNameless : AttemptAbsent;
  // The scan takes seconds. What happened meanwhile wins, and so does the end of the parent.
  if ((problem = attempt_problem(interface, instance, seen))) return problem;
  if (getppid() == 1) return AttemptStale;
  NSString *password = p->psk_len ? [[NSString alloc] initWithBytes:p->psk length:p->psk_len encoding:NSUTF8StringEncoding] : nil;
  timeline("associate begin");
  error = nil;
  const BOOL ok = [interface associateToNetwork:match password:password error:&error];
  // Do not print NSError descriptions: Apple may include network identifiers.
  timeline("associate returned ok=%d has_error=%d code=%ld", ok, error != nil, (long)error.code);
  return ok ? AttemptJoined : association_result(error);
}

static int attempt_from_stdin(uint64_t instance, uint32_t seen)
{
  alarm(AttemptDeadline);
  struct piano_wifi_profile p = {};
  int result = AttemptStale;
  if (!read_profile(STDIN_FILENO, &p)) {
    @autoreleasepool { result = attempt(&p, instance, seen); }
  }
  piano_wifi_profile_wipe(&p);
  return result;
}

struct boot_join {
  char *executable;
  const char *path;
  struct piano_wifi_profile_stamp stamp;
  int approved;
  uint64_t edition, waiting_since;
  const char *waiting;
  uint64_t instance;           // of the attempt that runs
  uint32_t seen;
};

// The owner's file is the consent to this join, so it is looked at before every step: one that is replaced is used from then on,
// one that is taken away ends the join.
static int approval(struct boot_join *b)
{
  const int fd = safe_open(b->path);
  if (fd < 0) return fd == -2 ? 0 : -1;
  struct stat st;
  if (fstat(fd, &st)) {
    close(fd);
    return -1;
  }
  const struct piano_wifi_profile_stamp stamp = {
    (uint64_t)st.st_ino, (uint64_t)st.st_size, st.st_mtimespec.tv_sec, st.st_mtimespec.tv_nsec,
    st.st_ctimespec.tv_sec, st.st_ctimespec.tv_nsec
  };
  if (!b->edition || !piano_wifi_profile_stamp_same(&stamp, &b->stamp)) {
    struct piano_wifi_profile p = {};
    const char *problem = read_profile(fd, &p);
    piano_wifi_profile_wipe(&p);
    b->stamp = stamp;
    ++b->edition;
    b->approved = problem ? -1 : 1;
    timeline("profile edition=%llu %s", (unsigned long long)b->edition, problem ? "refused" : "ok");
    if (problem) fprintf(stderr, "piano-wifi-join: the profile is not usable: %s; nothing handed over\n", problem);
  }
  close(fd);
  return b->approved;
}

static void look(void *context, const struct piano_join *j, struct piano_join_view *v)
{
  struct boot_join *b = context;
  *v = (struct piano_join_view){ .now = awake_seconds(), .approved = approval(b), .native = native_boot() };
  v->edition = b->edition;
  @autoreleasepool { (void)answering_interface(&v->instance, &v->airportd); }
  const int error = accepted_join(&v->accepted);
  if (error == ENOENT) v->native = -1;
  v->current = error ? -1 : current_join(v->accepted, j->own);
  v->location = location_service_pid();
}

static int powered(void *context)
{
  struct boot_join *b = context;
  char instance[24];
  uint64_t now;
  @autoreleasepool { (void)answering_interface(&now, NULL); }
  snprintf(instance, sizeof instance, "%llu", (unsigned long long)now);
  const int status = run_child((char *[]){ b->executable, "--power-query", instance, NULL }, -1, NULL, NULL);
  timeline("power %s", status == 0 ? "on" : status == 1 ? "off" : "unanswered");
  return status == 0;
}

static enum saved_profile provision_from_file(void *context)
{
  struct boot_join *b = context;
  const int fd = safe_open(b->path);
  if (fd < 0) return SavedUnavailable;
  const int status = run_child((char *[]){ b->executable, "--provision-stdin", NULL }, fd, NULL, NULL);
  close(fd);
  timeline("native provisioning=%s", status == SavedReady ? "verified" : status == SavedPreserved ? "preserved" : "unavailable");
  return status == SavedReady ? SavedReady : status == SavedPreserved ? SavedPreserved : SavedUnavailable;
}

static enum piano_join_consent locate(void *context)
{
  struct boot_join *b = context;
  const int status = run_child((char *[]){ b->executable, "--location-query", NULL }, -1, NULL, NULL);
  timeline("location consent=%s", status == ConsentGiven ? "given" : status == ConsentWithheld ? "withheld" : "unanswered");
  return status == ConsentGiven ? ConsentGiven : status == ConsentWithheld ? ConsentWithheld : ConsentUnanswered;
}

// While CoreWLAN works: another interface, or a request after the attempt's own, makes the answer worthless.
static int attempt_obsolete(void *context)
{
  const struct boot_join *b = context;
  uint64_t instance;
  uint32_t accepted;
  @autoreleasepool { (void)answering_interface(&instance, NULL); }
  return instance != b->instance || (!accepted_join(&accepted) && accepted && accepted - b->seen > 1);
}

static int associate(void *context, const struct piano_join *j)
{
  struct boot_join *b = context;
  char instance[24], seen[16];
  snprintf(instance, sizeof instance, "%llu", (unsigned long long)j->instance);
  snprintf(seen, sizeof seen, "%u", j->seen);
  const int fd = safe_open(b->path);
  if (fd < 0) return AttemptStale;
  b->instance = j->instance;
  b->seen = j->seen;
  const int status = run_child((char *[]){ b->executable, "--associate-stdin", instance, seen, NULL }, fd, attempt_obsolete, b);
  close(fd);
  static const char *const names[] = { "joined", "failed", "not-in-range", "name-withheld", "powered-off", "interface-changed",
                                       "association-present", "refused", "timeout" };
  timeline("attempt result=%s", status < 0 ? "ended" : status < (int)(sizeof names / sizeof *names) ? names[status] : "failed");
  return status < 0 ? AttemptTimeout : status;
}

// Looks every 2 s, and every 10 s once the same wait has gone on for 10 minutes.
static void pause_join(void *context, const struct piano_join *j)
{
  struct boot_join *b = context;
  const uint64_t now = awake_seconds();
  if (!b->waiting || strcmp(b->waiting, j->waiting)) {
    b->waiting = j->waiting;
    b->waiting_since = now;
    timeline("waiting for=%s", j->waiting);
  }
  sleep(now - b->waiting_since < 600 ? 2 : 10);
}

int main(int argc, char **argv)
{
  if (geteuid() != 0) {
    fprintf(stderr, "piano-wifi-join: run as root\n");
    return finish(1, "root");
  }
  if (argc == 2 && !strcmp(argv[1], "--provision-stdin")) return provision_from_stdin();
  if (argc == 2 && !strcmp(argv[1], "--location-query")) return location_consent();
  if (argc == 3 && !strcmp(argv[1], "--power-query")) {
    alarm(QueryDeadline);
    @autoreleasepool { return power_on(strtoull(argv[2], NULL, 10)) ? 0 : 1; }
  }
  if (argc == 4 && !strcmp(argv[1], "--associate-stdin"))
    return attempt_from_stdin(strtoull(argv[2], NULL, 10), (uint32_t)strtoul(argv[3], NULL, 10));
  timeline("start");
  struct boot_join b = { .executable = argv[0], .path = argc > 1 ? argv[1] : PIANO_WIFI_PROFILE_PATH };
  char boot[64];
  if (!boot_uuid(boot, sizeof boot) || !kick_completed(kick_receipt, boot)) return finish(1, "airportd-kick-missing");
  const struct piano_join_transport transport = { &b, look, powered, provision_from_file, locate, associate, pause_join };
  struct piano_join join = {};
  switch (piano_boot_join(&join, &transport)) {
    case JoinComplete:
      puts("PianoWifiBootAppleJoinV1: fresh SET20/profile receipt; one boot request complete");
      return finish(0, "complete");
    case JoinNative: return finish(0, "association-present-or-requested");
    case JoinPreserved: return finish(0, "owner-settings-preserved");
    case JoinWithdrawn: return finish(0, "profile-missing");
    case JoinDiagnostic: return finish(1, "boot-mode");
    default: return finish(1, b.approved == 1 ? "association-refused" : "profile-refused");
  }
}
