// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The whole helper against a simulated tablet: its clock, driver, airportd, locationd, keychain result and CoreWLAN are
// fixtures, the decisions, the receipts' parsing and the attempt are the production code. No network, keychain or location call.
#import <CoreLocation/CoreLocation.h>
#import <CoreWLAN/CoreWLAN.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

void driver_reset(void), driver_clock(uint64_t), driver_managed(void), driver_finish(int), driver_leave(void);
void driver_link_loss(void), driver_power(int);
uint64_t driver_current(void);
uint32_t driver_accept(uint32_t);

static const char kName[] = "fixture-secret-name", kSecret[] = "fixture-secret-password";
enum { Never = 1 << 30 };
typedef enum { ApiJoins, ApiFails, ApiHangs, ApiGone } Api;   // ApiGone: an error before the driver sees a request

static struct {
  uint64_t milliseconds;
  uint64_t driverAt, interfaceAt, airportdAt, locationStableAt, networkAt;
  int unit, power, locationOn, locationHangs, hidden, saved, savedFailures, trackless, unreadable, open;
  uint64_t entry;
  unsigned generation, airportd;
  const char *reply;
  size_t replySize;
  NSString *cached;
  Api api;
  long code;
  int takes;                          // the driver takes the request
  // what happened
  unsigned scans, associations, provisions, powerQueries, locationQueries, children, killed;
  uint64_t firstScan, lastAssociation, minimumGap;
} w;
static void (*script)(void);
static char profilePath[1024];

static uint64_t seconds(void) { return w.milliseconds / 1000; }
static void advance(uint64_t milliseconds)
{
  w.milliseconds += milliseconds;
  driver_clock(seconds());
  if (script) script();
  assert(seconds() < 200000);   // a scenario that never ends
}
static int once(uint64_t at)      // true in the first step at or after `at`
{
  static uint64_t fired[16];
  static unsigned count;
  if (at == UINT64_MAX) return count = 0;
  if (seconds() < at) return 0;
  for (unsigned i = 0; i < count; ++i)
    if (fired[i] == at) return 0;
  fired[count++] = at;
  return 1;
}
static uint32_t request(void)
{
  const uint32_t taken = driver_accept(w.generation + 1);
  if (taken) w.generation = taken;
  return taken;
}

@interface FixtureNetwork : NSObject
@end
@implementation FixtureNetwork
- (NSData *)ssidData { return w.hidden ? nil : [NSData dataWithBytes:kName length:sizeof kName - 1]; }
- (NSString *)bssid { return nil; }
@end

@interface FixtureClient : NSObject {
  int unit;
}
+ (instancetype)sharedWiFiClient;
- (CWInterface *)interfaceWithName:(NSString *)name;
@end
@implementation FixtureClient
+ (instancetype)sharedWiFiClient { return [self new]; }
- (CWInterface *)interfaceWithName:(NSString *)name {
  unit = [name substringFromIndex:2].intValue;
  assert(unit == w.unit && unit);     // en0 is the USB network
  return (CWInterface *)self;
}
- (BOOL)powerOn { return w.power; }
- (NSData *)ssidData { return w.cached ? [w.cached dataUsingEncoding:NSUTF8StringEncoding] : nil; }
- (NSSet *)scanForNetworksWithSSID:(NSData *)ssid error:(NSError **)error {
  assert(ssid.length == sizeof kName - 1 && error && w.power && unit == w.unit);
  if (!w.scans++) w.firstScan = seconds();
  advance(3000);
  return seconds() >= w.networkAt ? [NSSet setWithObject:[FixtureNetwork new]] : [NSSet set];
}
- (BOOL)associateToNetwork:(CWNetwork *)network password:(NSString *)password error:(NSError **)error {
  assert(network && error && unit == w.unit);
  assert(w.open ? !password : [password isEqualToString:[NSString stringWithUTF8String:kSecret]]);
  if (w.associations++) {
    const uint64_t gap = seconds() - w.lastAssociation;
    if (gap < w.minimumGap) w.minimumGap = gap;
  }
  w.lastAssociation = seconds();
  if (w.takes) assert(request());
  if (w.api == ApiHangs) return NO;
  if (w.api == ApiJoins) driver_finish(1);
  advance(1000);
  if (w.api == ApiJoins) return YES;
  *error = [NSError errorWithDomain:CWErrorDomain code:w.code userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithUTF8String:kName]}];
  return NO;
}
@end

@interface FixtureLocation : NSObject
@end
@implementation FixtureLocation
+ (BOOL)locationServicesEnabled { return w.locationOn; }
@end

static uint64_t fixture_clock(clockid_t clock)
{
  assert(clock == CLOCK_UPTIME_RAW);
  return w.milliseconds * 1000000;
}
static unsigned fixture_sleep(unsigned n) { advance(n * 1000ULL); return 0; }
static int fixture_usleep(useconds_t n) { advance(n / 1000); return 0; }

static int fixture_sysctl(const char *name, void *old, size_t *length, void *new, size_t newLength)
{
  assert(!new && !newLength);
  if (!strcmp(name, "kern.bootsessionuuid")) {
    assert(*length >= 37);
    memcpy(old, "11111111-0000-0000-0000-000000000000", *length = 37);
    return 0;
  }
  if (seconds() < w.driverAt) { errno = ENOENT; return -1; }
  if (!strcmp(name, "machdep.piano_wifi_native_boot")) {
    *(int *)old = 1;
    *length = sizeof(int);
    return 0;
  }
  if (!strcmp(name, "machdep.piano_wifi_join_current")) {
    if (w.trackless) { errno = ENOENT; return -1; }
    if (!old) return 0;
    if (w.unreadable) { errno = EIO; return -1; }
    const uint64_t current = driver_current();
    memcpy(old, &current, *length = sizeof current);
    return 0;
  }
  assert(!strcmp(name, "machdep.piano_wifi_join"));
  const int n = w.reply ? snprintf(old, *length, "%s", w.reply) :
      w.generation ? snprintf(old, *length, "set (generation %u): lengths only, source apple-set20", w.generation) :
                     snprintf(old, *length, "not set");
  assert(n > 0 && (size_t)n < *length);
  *length = w.replySize ? w.replySize : (size_t)n + 1;
  return 0;
}

static int interface_there(void) { return seconds() >= w.interfaceAt; }
static CFTypeRef fixture_property(CFStringRef key)
{
  if (CFEqual(key, CFSTR("piano-wifi-apple80211-answering")))
    return CFBridgingRetain([NSString stringWithFormat:@"en%d", w.unit]);
  assert(CFEqual(key, CFSTR("piano-wifi-airportd-adopted")));
  return seconds() >= w.airportdAt ? CFBridgingRetain(@(w.airportd)) : NULL;
}
static kern_return_t fixture_entry(uint64_t *entry) { *entry = w.entry; return KERN_SUCCESS; }

static int fixture_pids(void *buffer, int size)
{
  if (!buffer) return 1;
  assert(size >= (int)sizeof(pid_t));
  // Until it is stable it comes back every 3 s with another pid.
  *(pid_t *)buffer = seconds() < w.locationStableAt ? 1000 + (pid_t)(seconds() / 3) : 999;
  return 1;
}
static int fixture_name(int pid, void *buffer, uint32_t size) { (void)pid; return snprintf(buffer, size, "locationd"); }
static int fixture_lstat(const char *path, struct stat *st) { const int e = lstat(path, st); if (!e) st->st_uid = 0; return e; }
static int fixture_fstat(int fd, struct stat *st) { const int e = fstat(fd, st); if (!e) st->st_uid = 0; return e; }

static int fixture_spawn(pid_t *pid, const char *path, const posix_spawn_file_actions_t *actions, const posix_spawnattr_t *attr,
                         char *const argv[], char *const env[]);
static pid_t fixture_waitpid(pid_t pid, int *status, int options);
static int fixture_kill(pid_t pid, int signal);
static int childStatus;
static uint64_t childEnds;

#define posix_spawn fixture_spawn
#define waitpid fixture_waitpid
#define kill fixture_kill
#define sleep fixture_sleep
#define usleep fixture_usleep
#define clock_gettime_nsec_np fixture_clock
#define sysctlbyname fixture_sysctl
#define proc_listallpids fixture_pids
#define proc_name fixture_name
#define lstat fixture_lstat
#define fstat fixture_fstat
#define alarm(n) ((void)(n))
#define IOServiceGetMatchingService(port, match) ((io_service_t)(interface_there() ? 7 : 0))
#define IORegistryEntryCreateCFProperty(service, key, allocator, options) fixture_property(key)
#define IORegistryEntryGetRegistryEntryID(service, entry) fixture_entry(entry)
#define IOObjectRelease(service) ((void)0)
#define CWWiFiClient FixtureClient
#define CLLocationManager FixtureLocation
#define main production_main
#include "tooling/native/piano-wifi-join/piano-wifi-join.m"
#undef main
#undef lstat
#undef fstat

static int fixture_spawn(pid_t *pid, const char *path, const posix_spawn_file_actions_t *actions, const posix_spawnattr_t *attr,
                         char *const argv[], char *const env[])
{
  (void)attr; (void)env;
  assert(!strcmp(path, "helper") && !strcmp(argv[0], path) && actions);
  int code = 0, hangs = 0;
  if (!strcmp(argv[1], "--power-query")) {
    ++w.powerQueries;
    code = power_on(strtoull(argv[2], NULL, 10)) ? 0 : 1;
  } else if (!strcmp(argv[1], "--location-query")) {
    ++w.locationQueries;
    if (!(hangs = w.locationHangs)) code = location_consent();
  } else if (!strcmp(argv[1], "--provision-stdin")) {
    assert(w.power);
    code = w.provisions++ < (unsigned)w.savedFailures ? SavedUnavailable : w.saved;
  } else {
    assert(!strcmp(argv[1], "--associate-stdin") && argv[4] == NULL);
    const int fd = open(profilePath, O_RDONLY);
    struct piano_wifi_profile p = {};
    assert(fd >= 0 && !read_profile(fd, &p));
    close(fd);
    const unsigned before = w.associations;
    code = attempt(&p, strtoull(argv[2], NULL, 10), (uint32_t)strtoul(argv[3], NULL, 10));
    hangs = w.api == ApiHangs && w.associations != before;
    piano_wifi_profile_wipe(&p);
  }
  *pid = 100 + (pid_t)++w.children;
  childStatus = hangs ? SIGALRM : code << 8;
  childEnds = hangs ? w.milliseconds + 1000 * (strcmp(argv[1], "--associate-stdin") ? QueryDeadline : AttemptDeadline) : 0;
  return 0;
}
static pid_t fixture_waitpid(pid_t pid, int *status, int options)
{
  if (w.milliseconds < childEnds) {
    if (options & WNOHANG) return 0;
    advance(childEnds - w.milliseconds);
  }
  *status = childStatus;
  return pid;
}
static int fixture_kill(pid_t pid, int signal)
{
  assert(pid > 100 && signal == SIGKILL);
  ++w.killed;
  childEnds = 0;
  childStatus = SIGKILL;
  return 0;
}

static void write_profile(const char *text)
{
  char temporary[1100];
  snprintf(temporary, sizeof temporary, "%s.new", profilePath);
  const int fd = open(temporary, O_CREAT | O_TRUNC | O_WRONLY, 0600);
  assert(fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text) && !close(fd));
  assert(!rename(temporary, profilePath));
}
static void fresh(void (*events)(void))
{
  char text[256];
  memset((void *)&w, 0, sizeof w);
  w.unit = 2;
  w.entry = 0x100000abc;
  w.airportd = 77;
  w.power = w.locationOn = w.takes = 1;
  w.minimumGap = Never;
  script = events;
  once(UINT64_MAX);
  driver_reset();
  driver_clock(0);
  childEnds = 0;
  snprintf(text, sizeof text, "ssid=%s\nsecurity=wpa2-psk\npsk=%s\n", kName, kSecret);
  write_profile(text);
}
static enum piano_join_action run(void)
{
  struct boot_join b = { .executable = "helper", .path = profilePath };
  const struct piano_join_transport transport = { &b, look, powered, provision_from_file, locate, associate, pause_join };
  struct piano_join join = {};
  return piano_boot_join(&join, &transport);
}
static void withdraw_at(uint64_t at) { if (once(at)) assert(!unlink(profilePath)); }

// ---- the services are late

static void test_everything_late(void)
{
  fresh(NULL);
  w.driverAt = 700;             // the former limits: 30 s for the driver, 480 s for all of it
  w.interfaceAt = 1400;
  w.airportdAt = 2100;
  w.locationStableAt = 3000;
  w.networkAt = 9000;
  w.savedFailures = 5;          // the former limit: 2 tries
  assert(run() == JoinComplete && w.associations == 1);
  assert(w.firstScan >= 3000 + LocationStableSeconds && w.lastAssociation >= 9000);
  assert(w.lastAssociation <= 9000 + JoinRetrySeconds + 10 && w.provisions == 6);
}
static void test_prompt_when_all_is_there(void)
{
  fresh(NULL);
  assert(run() == JoinComplete && w.associations == 1 && w.provisions == 1);
  assert(w.firstScan >= JoinGraceSeconds && w.firstScan <= JoinGraceSeconds + 4);
}
static void test_open_network(void)
{
  fresh(NULL);
  w.open = 1;
  w.networkAt = 2000;
  write_profile("ssid=fixture-secret-name\nsecurity=open\n");
  assert(run() == JoinComplete && w.associations == 1 && w.lastAssociation >= 2000);
}
static void test_grace_begins_with_the_interface(void)
{
  fresh(NULL);
  w.interfaceAt = 1000;
  assert(run() == JoinComplete && w.firstScan >= 1000 + JoinGraceSeconds && w.firstScan <= 1000 + JoinGraceSeconds + 4);
}
static void airportd_joins(void) { if (once(1020)) { assert(request()); driver_finish(1); } }
static void test_native_join_first(void)
{
  fresh(airportd_joins);
  w.interfaceAt = 1000;
  assert(run() == JoinNative && !w.scans && !w.associations && w.provisions == 1);
}
static void unreadable_until(void) { w.unreadable = seconds() < 900; }
static void test_unreadable_state(void)
{
  fresh(unreadable_until);
  w.unreadable = 1;
  assert(run() == JoinComplete && w.firstScan >= 900);
}

// ---- consent

static void location_later(void) { w.locationOn = seconds() >= 5000; }
static void test_location_withheld(void)
{
  fresh(location_later);
  w.locationOn = 0;
  assert(run() == JoinComplete && w.firstScan >= 5000 && w.firstScan <= 5000 + QueryRetrySeconds + 4);
  assert(w.provisions == 1);    // the saved network is not held back by it
}
static void withdraw_late(void) { withdraw_at(20000); }
static void test_location_never(void)
{
  fresh(withdraw_late);
  w.locationOn = 0;
  assert(run() == JoinWithdrawn && !w.scans && !w.associations && w.provisions == 1 && seconds() >= 20000);
  assert(w.locationQueries < 400);
}
static void location_answers(void) { w.locationHangs = seconds() < 600; }
static void test_location_unanswered(void)
{
  fresh(location_answers);
  w.locationHangs = 1;
  assert(run() == JoinComplete && w.firstScan >= 600 && w.locationQueries > 2);
}
static void test_name_withheld(void)
{
  fresh(withdraw_late);
  w.hidden = 1;                 // macOS lists networks to this program without their names
  assert(run() == JoinWithdrawn && w.scans > 1 && w.scans < 100 && !w.associations);
}
static void test_owner_settings(void)
{
  fresh(NULL);
  w.saved = SavedPreserved;     // auto-join off, or another password saved
  assert(run() == JoinPreserved && !w.scans && !w.associations);
}
static void test_profile_refused(void)
{
  fresh(NULL);
  assert(!chmod(profilePath, 0644));
  assert(run() == JoinRefused && !w.children);
  fresh(NULL);
  write_profile("ssid=fixture-secret-name\nsecurity=wpa2-psk\npsk=short\n");
  assert(run() == JoinRefused && !w.children);
  fresh(NULL);
  assert(!unlink(profilePath));
  assert(run() == JoinWithdrawn && !w.children);
}
static void profile_replaced(void)
{
  if (once(5000)) {
    write_profile("ssid=fixture-secret-name\nsecurity=wpa2-psk\npsk=fixture-secret-password\n# edited\n");
    w.networkAt = 0;
  }
}
static void test_profile_replaced(void)
{
  fresh(profile_replaced);
  w.networkAt = Never;
  assert(run() == JoinComplete && w.provisions == 2 && w.lastAssociation <= 5000 + 20);
}

// ---- retry and replacement

static void api_recovers(void) { if (once(400)) { w.api = ApiJoins; w.takes = 1; } }
static void test_api_retry(void)
{
  fresh(api_recovers);
  w.api = ApiGone;              // airportd does not answer yet: no request reaches the driver
  w.takes = 0;
  w.code = kCWIPCFailureErr;
  assert(run() == JoinComplete && w.associations > 2 && w.minimumGap >= RefusedRetrySeconds && w.generation == 1);
}
static void test_timeout_retry(void)
{
  fresh(api_recovers);
  w.api = ApiFails;
  w.code = kCWSupplicantTimeoutErr;
  assert(run() == JoinComplete && w.associations > 2 && w.minimumGap >= RefusedRetrySeconds);
  assert(w.generation == w.associations);
}
static void driver_joins_late(void) { if (w.associations && seconds() >= w.lastAssociation + 6) driver_finish(1); }
static void test_late_success_is_kept(void)
{
  fresh(driver_joins_late);
  w.api = ApiFails;             // the API gives up while the driver still works on the request, which then succeeds
  w.code = kCWTimeoutErr;
  assert(run() == JoinComplete && w.associations == 1 && driver_current() == 1);
}
static void test_wrong_password(void)
{
  fresh(NULL);
  w.api = ApiFails;
  w.code = kCWInvalidPMKErr;
  assert(run() == JoinRefused && w.associations == 1);
}
static void controller_restarts(void)
{
  if (w.associations == 1 && w.api == ApiHangs && seconds() >= w.lastAssociation + 5) {
    w.entry += 9;
    w.unit = 3;
    w.api = ApiJoins;
    driver_power(0);
    driver_power(1);
  }
}
static void test_controller_replaced(void)
{
  fresh(controller_restarts);
  w.api = ApiHangs;
  assert(run() == JoinComplete && w.killed == 1 && w.associations == 2 && w.powerQueries == 2);
  assert(w.minimumGap >= JoinGraceSeconds && w.minimumGap < AttemptDeadline);
}
static void controller_restarts_in_scan(void) { if (w.scans == 1 && once(1)) { w.entry += 9; w.unit = 3; } }
static void test_controller_replaced_in_scan(void)
{
  fresh(controller_restarts_in_scan);
  assert(run() == JoinComplete && w.associations == 1 && w.unit == 3 && w.scans == 2);
}
static void api_answers(void) { if (seconds() >= 300) w.api = ApiJoins; }
static void test_hung_api(void)
{
  fresh(api_answers);
  w.api = ApiHangs;             // its alarm ends the child, and the join goes on
  assert(run() == JoinComplete && w.associations >= 2 && !w.killed && w.minimumGap >= AttemptDeadline);
}

// ---- other requests and stops

static void user_joins_in_scan(void) { if (w.scans == 1 && once(1)) { assert(request()); driver_finish(1); } }
static void test_user_join_in_scan(void)
{
  fresh(user_joins_in_scan);
  assert(run() == JoinNative && !w.associations && driver_current() == 1);
}
static void user_joins_in_attempt(void)
{
  if (w.associations == 1 && seconds() >= w.lastAssociation + 5 && once(1)) { assert(request()); driver_finish(1); }
}
static void test_user_join_in_attempt(void)
{
  fresh(user_joins_in_attempt);
  w.api = ApiHangs;
  assert(run() == JoinNative && w.associations == 1 && w.killed == 1 && driver_current() == 2);
}
static void joined_and_left(void) { if (once(700)) { assert(request()); driver_finish(1); driver_leave(); } }
static void test_disconnect(void)
{
  fresh(joined_and_left);
  w.networkAt = Never;
  assert(run() == JoinNative && !w.associations && !driver_current());
}
static void left_during_attempt(void)
{
  if (w.associations == 1 && w.generation == 1) driver_leave();
  withdraw_at(30000);
}
static void test_disconnect_own(void)
{
  fresh(left_during_attempt);
  w.api = ApiFails;
  w.code = kCWErr;
  assert(run() == JoinWithdrawn && w.associations == 1 && seconds() >= 30000);
}
static void airportd_restarts(void) { if (once(9000)) { w.airportd = 88; w.api = ApiJoins; } }
static void test_failure_waits_for_a_change(void)
{
  fresh(airportd_restarts);
  w.api = ApiFails;
  w.code = kCWErr;
  assert(run() == JoinComplete && w.associations == 2 && w.lastAssociation >= 9000 + JoinGraceSeconds);
}
static void managed_refused(void)
{
  if (once(50)) { assert(request()); driver_managed(); }
  if (once(51)) assert(driver_current() == 1);
  if (once(58)) driver_finish(0);
}
static void test_refused_trust(void)
{
  // The system refuses the certificate of a managed network. The helper neither asks again nor joins another network instead.
  fresh(managed_refused);
  w.networkAt = 100;
  assert(run() == JoinNative && !w.associations && w.generation == 1);
}
static void refused_unseen(void) { if (w.scans == 1 && once(1)) { assert(request()); driver_managed(); driver_finish(0); } }
static void test_refused_trust_between_looks(void)
{
  fresh(refused_unseen);
  assert(run() == JoinNative && !w.associations && !driver_current());
}
static void power_later(void) { if (once(3000)) { driver_power(1); w.power = 1; } }
static void test_power_off(void)
{
  fresh(power_later);
  driver_power(0);
  w.power = 0;
  assert(run() == JoinComplete && w.firstScan >= 3000 + JoinGraceSeconds && w.powerQueries < 70);
}
static void off_in_scan(void)
{
  if (w.scans == 1 && once(1)) { driver_power(0); w.power = 0; }
  withdraw_at(20000);
}
static void test_power_off_in_scan(void)
{
  fresh(off_in_scan);
  assert(run() == JoinWithdrawn && w.scans == 1 && !w.associations);
}
static void test_kernel_without_current_receipt(void)
{
  fresh(NULL);
  w.trackless = 1;
  assert(request());
  driver_link_loss();
  assert(run() == JoinNative && !w.scans);
  fresh(NULL);
  w.trackless = 1;
  w.cached = @"another";
  assert(run() == JoinNative && !w.scans);
  fresh(api_recovers);
  w.trackless = 1;
  w.api = ApiFails;
  w.code = kCWTimeoutErr;
  assert(run() == JoinComplete && w.associations > 1);
}
static void test_link_lost_before_the_start(void)
{
  fresh(NULL);
  assert(request());
  driver_finish(1);
  driver_link_loss();
  assert(run() == JoinComplete && w.associations == 1 && w.generation == 2);
}
static void test_receipt_parsing(void)
{
  uint32_t generation;
  fresh(NULL);
  w.reply = "set (generation 4294967295): source apple-set20";
  assert(!accepted_join(&generation) && generation == UINT32_MAX);
  w.replySize = strlen(w.reply);         // no terminator
  assert(!accepted_join(&generation) && !generation);
  w.replySize = 0;
  const char *bad[] = { "set (generation 9: source apple-set20", "set (generation 4294967297): source apple-set20",
                        "set (generation +9): source apple-set20", "set (generation 9): source apple-set20-truncated",
                        "set (generation 9): source file" };
  for (size_t i = 0; i < sizeof bad / sizeof *bad; ++i) {
    w.reply = bad[i];
    assert(!accepted_join(&generation) && !generation);
  }
}

int main(int argc, char **argv)
{
  assert(argc == 2);
  snprintf(profilePath, sizeof profilePath, "%s", argv[1]);
#define T(name) { #name, test_##name }
  const struct { const char *name; void (*test)(void); } tests[] = {
    T(everything_late), T(prompt_when_all_is_there), T(open_network), T(grace_begins_with_the_interface), T(native_join_first),
    T(unreadable_state), T(location_withheld), T(location_never), T(location_unanswered), T(name_withheld), T(owner_settings),
    T(profile_refused), T(profile_replaced), T(api_retry), T(timeout_retry), T(late_success_is_kept), T(wrong_password),
    T(controller_replaced), T(controller_replaced_in_scan), T(hung_api), T(user_join_in_scan), T(user_join_in_attempt),
    T(disconnect), T(disconnect_own), T(failure_waits_for_a_change), T(refused_trust), T(refused_trust_between_looks),
    T(power_off), T(power_off_in_scan), T(kernel_without_current_receipt), T(link_lost_before_the_start), T(receipt_parsing),
  };
  for (size_t i = 0; i < sizeof tests / sizeof *tests; ++i) {
    printf("== %s\n", tests[i].name);
    fflush(stdout);
    tests[i].test();
  }
  printf("late_join_host: %zu scenarios passed\n", sizeof tests / sizeof *tests);
}
