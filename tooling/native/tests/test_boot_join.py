#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Offline acceptance of the airportd kick, the saved network and the profile file. The join itself: piano-wifi-join/tests."""
import os
import signal
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

W = Path(__file__).resolve().parents[3]
HOST_FLAGS = ['-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-fno-sanitize-recover=all']

class BootJoinTests(unittest.TestCase):
    def test_airportd_kick_starts_fallback_once(self):
        source = (W / 'tooling/userland/piano-airportd-kick/piano-airportd-kick.sh').read_text()
        with tempfile.TemporaryDirectory() as d:
            path = Path(d)
            calls = path / 'calls'
            marker = path / 'marker'
            scripts = {
                'sleep': f"""if [ "$1" = 5 ] && test -e '{path / 'fail-adoption'}'; then
  test ! -e '{marker}' || exit 1
  echo deferred > '{path / 'deferred'}'
  echo 43 > '{path / 'adopted'}'
fi""",
                'sysctl': f"""case "$2" in
  kern.bootargs) echo 'piano-wifi-native-boot=1 fixture' ;;
  machdep.piano_wifi_native_boot) test -e '{path / 'diagnostic'}' && echo 0 || echo 1 ;;
  machdep.*) echo 1 ;;
  *) echo fixture-boot ;;
esac""",
                'ioreg': f"""echo '"piano-wifi-apple80211-answering"'
echo '"BSD Name" = "en0"'
if test -e '{path / 'adopted'}'; then
  printf '"piano-wifi-airportd-adopted" = %s\n' "$(cat '{path / 'adopted'}')"
fi""",
                'launchctl': f"""echo "$*" >> '{calls}'
case "$1 $2" in
  'kickstart -k'|'kickstart system/com.apple.airportd')
    test ! -e '{path / 'fail-kick'}' || exit 1
    echo 43 > '{path / 'pid'}'
    test -e '{path / 'fail-adoption'}' || echo 43 > '{path / 'adopted'}'
    ;;
  'print system/com.apple.airportd')
    test -f '{path / 'pid'}' && printf '   pid = %s\n' "$(cat '{path / 'pid'}')"
    ;;
  *) exit 1 ;;
esac""",
            }
            join = path / 'join'   # the boot join itself, run after the marker is written
            scripts['join'] = f"test -f '{marker}' && echo joined >> '{calls}'"
            for name, script in scripts.items():
                tool = path / name
                tool.write_text(f'#!/bin/sh\n{script}\n')
                tool.chmod(0o755)
            for original, replacement in {
                '/usr/sbin/sysctl': path / 'sysctl',
                '/usr/sbin/ioreg': path / 'ioreg',
                '/bin/launchctl': path / 'launchctl',
                '/var/run/piano-airportd-kick': marker,
                '/usr/local/libexec/piano-wifi-join': join,
                '/private/var/log/piano-wifi-join.log': path / 'join.log',
                '/dev/console': path / 'console',
                '/usr/bin/logger': '/usr/bin/true',
                'sleep ': str(path / 'sleep') + ' ',
            }.items():
                self.assertIn(original, source)
                source = source.replace(original, str(replacement))
            script = path / 'kick.sh'
            script.write_text(source)
            (path / 'diagnostic').touch()
            subprocess.run(['/bin/sh', str(script)], check=True, capture_output=True)
            self.assertFalse(calls.exists())
            self.assertFalse(marker.exists())
            (path / 'diagnostic').unlink()
            (path / 'pid').write_text('42\n')
            (path / 'adopted').write_text('41\n')  # stale evidence from an earlier daemon
            (path / 'fail-kick').touch()
            self.assertNotEqual(subprocess.run(['/bin/sh', str(script)], capture_output=True).returncode, 0)
            self.assertFalse(marker.exists())
            self.assertNotIn('joined', calls.read_text())
            (path / 'fail-kick').unlink()
            calls.unlink()
            (path / 'fail-adoption').touch()
            result = subprocess.run(['/bin/sh', str(script)], capture_output=True, text=True, timeout=60, check=True)
            self.assertTrue((path / 'deferred').exists())
            (path / 'fail-adoption').unlink()
            self.assertIn('PianoWifiAirportdKickV1 helper=started', result.stdout)
            self.assertIn('complete mode=restarted pid=43', result.stdout)
            self.assertEqual(marker.read_text(), 'fixture-boot\n')
            subprocess.run(['/bin/sh', str(script)], check=True, capture_output=True)
            self.assertEqual([line for line in calls.read_text().splitlines() if line.startswith(('kickstart ', 'joined'))],
                             ['kickstart -k system/com.apple.airportd', 'joined'])
            joined = path / 'marker.joined'
            self.assertEqual(joined.read_text(), 'fixture-boot\n')

            def kick():
                """A run by a helper: its own process group, which launchd ends with the helper."""
                return subprocess.Popen(['/bin/sh', str(script)], start_new_session=True, stdout=subprocess.DEVNULL)

            def joins():
                return calls.read_text().split().count('joined') if calls.exists() else 0

            # Killed between the adoption's marker and the join, and killed inside the join: the next run joins, without a new adoption.
            slow, fast = f"#!/bin/sh\necho joined >> '{calls}'\nexec /bin/sleep 30\n", join.read_text()
            for cut in ('before the join', 'in the join', 'stopped in the join'):
                with self.subTest(cut=cut):
                    joined.unlink(missing_ok=True)
                    calls.unlink(missing_ok=True)
                    if cut != 'before the join':
                        join.write_text(slow)
                        run = kick()
                        for _ in range(400):
                            if joins():
                                break
                            time.sleep(0.01)
                        self.assertEqual(joins(), 1)
                        if cut == 'in the join':
                            os.killpg(run.pid, signal.SIGKILL)
                        else:
                            run.terminate()   # PianoHelper's SIGTERM goes to the task itself: the join ends with it
                        run.wait(timeout=5)
                        time.sleep(0.05)
                        with self.assertRaises(ProcessLookupError):
                            os.killpg(run.pid, 0)
                        calls.unlink()
                        join.write_text(fast)
                    self.assertFalse(joined.exists())
                    for _ in range(2):   # the second run finds a finished join
                        self.assertEqual(kick().wait(timeout=10), 0)
                    self.assertEqual(calls.read_text().split(), ['joined'])
            # A join that ended in failure is finished too: no new attempt.
            joined.unlink()
            calls.unlink()
            join.write_text(fast + 'exit 1\n')
            self.assertEqual(kick().wait(timeout=10), 1)
            self.assertEqual(kick().wait(timeout=10), 0)
            self.assertEqual(joins(), 1)
            join.write_text(fast)
            marker.unlink()
            calls.unlink()
            result = subprocess.run(['/bin/sh', str(script)], check=True, capture_output=True, text=True)
            self.assertIn('complete mode=observed pid=43', result.stdout)
            self.assertNotIn('kickstart -k', calls.read_text())
            marker.unlink()
            calls.unlink()
            (path / 'pid').unlink()
            result = subprocess.run(['/bin/sh', str(script)], check=True, capture_output=True, text=True)
            self.assertIn('complete mode=started pid=43', result.stdout)
            self.assertIn('kickstart system/com.apple.airportd', calls.read_text())
            self.assertNotIn('kickstart -k', calls.read_text())

    def test_native_profile_idempotence(self):
        # A real CoreWiFi external-form round trip backed by a synthetic store.
        # The test never opens the host's Keychain or sends airportd a write.
        source = r'''
#import <Foundation/Foundation.h>
#import <CoreWLAN/CoreWLAN.h>
#import <Security/Security.h>
#include <assert.h>
static NSDictionary *records;
static NSString *credential;
static unsigned adds, credentialAdds;
@interface FixtureStore : NSObject
- (instancetype)initWithType:(NSInteger)type identifier:(NSString *)identifier;
- (void)activate;
- (NSDictionary *)dictionaryRepresentation;
@end
@implementation FixtureStore
- (instancetype)initWithType:(NSInteger)type identifier:(NSString *)identifier {
  assert(type == 1 && [identifier isEqualToString:@"com.apple.wifi.known-networks"]);
  return [super init];
}
- (void)activate {}
- (NSDictionary *)dictionaryRepresentation { return records; }
@end
static Class fixture_class(NSString *name) {
  return [name isEqualToString:@"CWFKeyValueStore"] ? FixtureStore.class : NSClassFromString(name);
}
static OSStatus fixture_interaction(Boolean allowed) {
  assert(!allowed);
  return errSecSuccess;
}
static OSStatus fixture_open(const char *path, SecKeychainRef *keychain) {
  assert(!strcmp(path, "/Library/Keychains/System.keychain"));
  *keychain = (SecKeychainRef)CFRetain(kCFNull);
  return errSecSuccess;
}
static OSStatus fixture_unlock(SecKeychainRef keychain, UInt32 n, const void *password, Boolean usePassword) {
  assert(keychain && !n && !password && !usePassword);
  return errSecSuccess;
}
static OSStatus fixture_find(CWKeychainDomain domain, NSData *ssid, NSString **password) {
  assert(domain == kCWKeychainDomainSystem && ssid.length);
  *password = credential;
  return credential ? errSecSuccess : errSecItemNotFound;
}
static OSStatus fixture_trust(const char *path, SecTrustedApplicationRef *app) {
  assert(!path || !strcmp(path, "/usr/libexec/airportd"));
  *app = (SecTrustedApplicationRef)CFRetain(kCFNull);
  return errSecSuccess;
}
static OSStatus fixture_group(const char *group, SecCertificateRef cert, SecTrustedApplicationRef *app) {
  assert(!strcmp(group, "AirPort") && !cert);
  return fixture_trust(NULL, app);
}
static OSStatus fixture_access(CFStringRef title, CFArrayRef apps, SecAccessRef *access) {
  assert(CFEqual(title, CFSTR("AirPort")) && CFArrayGetCount(apps) == 3);
  *access = (SecAccessRef)CFRetain(kCFNull);
  return errSecSuccess;
}
static OSStatus fixture_create(SecItemClass type, const SecKeychainAttributeList *attrs, UInt32 length,
                               const void *bytes, SecKeychainRef keychain, SecAccessRef access,
                               SecKeychainItemRef *item) {
  assert(type == kSecGenericPasswordItemClass && attrs->count == 4 && keychain && access && !item);
  ++credentialAdds;
  credential = [[NSString alloc] initWithBytes:bytes length:length encoding:NSUTF8StringEncoding];
  return errSecSuccess;
}
#define NSClassFromString fixture_class
#define CWAddNetworkProfile fixture_add
#define SecKeychainSetUserInteractionAllowed fixture_interaction
#define SecKeychainOpen fixture_open
#define SecKeychainUnlock fixture_unlock
#define CWKeychainFindWiFiPassword fixture_find
#define SecTrustedApplicationCreateFromPath fixture_trust
#define SecTrustedApplicationCreateApplicationGroup fixture_group
#define SecAccessCreate fixture_access
#define SecKeychainItemCreateFromContent fixture_create
#define main production_main
#include "tooling/native/piano-wifi-join/piano-wifi-join.m"
#undef main
@interface CWFNetworkProfile (Fixture)
@property (readonly) NSDictionary *externalForm;
- (void)setSystemMode:(BOOL)on;
- (void)setAutoJoinDisabled:(BOOL)disabled;
@end
OSStatus fixture_add(CWNetworkProfile *legacy, SFAuthorization *authorization) {
  assert(!authorization);
  ++adds;
  CWFNetworkProfile *profile = [legacy coreWiFiNetworkProfile];
  [profile setSystemMode:YES];
  NSMutableDictionary *next = [records mutableCopy];
  next[profile.identifier] = profile.externalForm;
  records = next;
  return errSecSuccess;
}
int main(void) {
  @autoreleasepool {
    struct piano_wifi_profile p;
    const char input[] = "ssid=fixture-network\nsecurity=open\n";
    assert(!piano_wifi_profile_parse((const uint8_t *)input,sizeof input-1,&p));
    NSData *ssid = [NSData dataWithBytes:p.ssid length:p.ssid_len];
    NSString *key = @"wifi.network.ssid.fixture-network";
    NSString *other = @"wifi.network.ssid.fixture-other";
    records = @{other:@{}};
    assert(provision(&p) == SavedReady && adds == 1 && records.count == 2 && records[other]);
    assert(provision(&p) == SavedReady && adds == 1);
    CWFNetworkProfile *native = [[fixture_class(@"CWFNetworkProfile") alloc] initWithExternalForm:records[key]];
    assert([native.identifier isEqualToString:key] && native.isSystemMode);
    [native setAutoJoinDisabled:YES];
    records = @{key:native.externalForm};
    assert(provision(&p) == SavedPreserved && adds == 1);
    [native setAutoJoinDisabled:NO];
    records = @{key:native.externalForm, other:native.externalForm};
    assert(provision(&p) == SavedPreserved && adds == 1);
    records = nil;
    assert(provision(&p) == SavedUnavailable && adds == 1);
    piano_wifi_profile_wipe(&p);
    CWMutableNetworkProfile *legacy = [CWMutableNetworkProfile networkProfile];
    legacy.ssidData = ssid;
    legacy.security = kCWSecurityWPA2Personal;
    native = [legacy coreWiFiNetworkProfile];
    [native setSystemMode:YES];
    assert(native.supportedSecurityTypes == 0x50);
    records = @{key:native.externalForm};
    assert(known_profile_state(records,ssid,0x50,YES) == KnownMatches);
    assert(known_profile_state(records,ssid,0x10,NO) == KnownMatches);
    assert(known_profile_state(records,ssid,0x10,YES) == KnownPreserve);
    const char wpa[] = "ssid=fixture-network\nsecurity=wpa2-psk\npsk=fixture-only\n";
    assert(!piano_wifi_profile_parse((const uint8_t *)wpa, sizeof wpa-1, &p));
    records = @{};
    assert(provision(&p) == SavedReady && adds == 2 && credentialAdds == 1 && records.count == 1);
    assert(provision(&p) == SavedReady && adds == 2 && credentialAdds == 1);
    credential = @"owner-replacement";
    assert(provision(&p) == SavedPreserved && adds == 2 && credentialAdds == 1);
    piano_wifi_profile_wipe(&p);
  }
}
'''
        with tempfile.TemporaryDirectory() as d:
            path = Path(d)
            (path / 'test.m').write_text(source)
            subprocess.run(['xcrun', 'clang', *HOST_FLAGS, '-fobjc-arc', '-I', str(W),
                            str(path / 'test.m'), '-framework', 'Foundation', '-framework', 'CoreWLAN',
                            '-framework', 'Security', '-framework', 'CoreLocation', '-framework', 'IOKit', '-o', str(path / 'test')],
                           check=True, capture_output=True)
            subprocess.run([str(path / 'test')], check=True, capture_output=True)

    def test_actual_profile_safety(self):
        # Ownership and boot UUID are synthesized. The open and validation paths are real.
        source = r'''
#import <Foundation/Foundation.h>
#include <assert.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
static int fixture_lstat(const char *p, struct stat *s) {int e=lstat(p,s);if(!e)s->st_uid=0;return e;}
static int fixture_fstat(int fd, struct stat *s) {int e=fstat(fd,s);if(!e)s->st_uid=0;return e;}
static int fixture_boot_sysctl(const char *name, void *old, size_t *len, void *new, size_t newlen) {
  static const char uuid[] = "11111111-0000-0000-0000-000000000000";
  assert(!strcmp(name, "kern.bootsessionuuid") && *len >= sizeof uuid && !new && !newlen);
  memcpy(old, uuid, sizeof uuid);
  *len = sizeof uuid;
  return 0;
}
#define lstat fixture_lstat
#define fstat fixture_fstat
#define sysctlbyname fixture_boot_sysctl
#define main production_main
#include "tooling/native/piano-wifi-join/piano-wifi-join.m"
#undef main
int main(int argc,char **argv) {
 (void)argc; int fd=safe_open(argv[1]); assert(fd>=0); close(fd);
 char boot[64]; assert(boot_uuid(boot,sizeof boot));
 FILE *marker=fopen(argv[1],"w"); assert(marker && fprintf(marker,"%s\n",boot)>0); fclose(marker);
 assert(kick_completed(argv[1],boot));
 assert(!kick_completed(argv[1],"01234567-0000-0000-0000-000000000000"));
 assert(!kick_completed(argv[2],boot) && !kick_completed(argv[3],boot));
 chmod(argv[1],0644); assert(!kick_completed(argv[1],boot)); chmod(argv[1],0600);
 chmod(argv[1],0644); assert(safe_open(argv[1])<0); chmod(argv[1],0600);
 assert(safe_open(argv[2])==-2); assert(safe_open(argv[3])<0); assert(safe_open(argv[4])<0);
 struct piano_wifi_profile p; const char *good="ssid=fixture\nsecurity=wpa2-psk\npsk=fixture-only\n";
 assert(!piano_wifi_profile_parse((const uint8_t*)good,(uint32_t)strlen(good),&p)); piano_wifi_profile_wipe(&p);
 assert(piano_wifi_profile_parse((const uint8_t*)good,(uint32_t)strlen(good)-1,&p)); piano_wifi_profile_wipe(&p);
}
'''
        with tempfile.TemporaryDirectory() as d:
            path=Path(d); path.chmod(0o700); profile=path/'profile';profile.write_text('fixture\n');profile.chmod(0o600)
            (path/'link').symlink_to(profile);(path/'test.m').write_text(source)
            os.mkfifo(path / 'fifo', 0o600)
            subprocess.run(['xcrun','clang',*HOST_FLAGS,'-fobjc-arc','-I',str(W),str(path/'test.m'),'-framework','Foundation',
                            '-framework','CoreWLAN','-framework','Security','-framework','CoreLocation','-framework','IOKit',
                            '-o',str(path/'test')],check=True,capture_output=True)
            subprocess.run([str(path/'test'),str(profile),str(path/'missing'),str(path/'link'),str(path/'fifo')],check=True,timeout=15,capture_output=True)

if __name__=='__main__': unittest.main()
