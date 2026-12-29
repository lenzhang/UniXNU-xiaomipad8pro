// SPDX-License-Identifier: GPL-2.0-or-later
// Never read or write host preferences.
#pragma once
static id fixtureOverride, fixtureCountry, fixtureLocale;
static BOOL fixtureWritable = YES;
static unsigned fixtureWrites;
static CFPropertyListRef fixtureCopy(CFStringRef key, CFStringRef domain, CFStringRef user, CFStringRef host)
{
  assert(CFEqual(user, kCFPreferencesAnyUser) && CFEqual(host, kCFPreferencesAnyHost));
  if (CFEqual(key, CFSTR("AntiBandingHz"))) {
    assert(CFEqual(domain, CFSTR("com.unixnu.PianoCamera.Extension")));
    return CFBridgingRetain(fixtureOverride);
  }
  assert(CFEqual(domain, kCFPreferencesAnyApplication));
  if (CFEqual(key, CFSTR("Country"))) return CFBridgingRetain(fixtureCountry);
  assert(CFEqual(key, CFSTR("AppleLocale")));
  return CFBridgingRetain(fixtureLocale);
}

static __attribute__((unused)) void fixtureSet(CFStringRef key, CFPropertyListRef value, CFStringRef domain, CFStringRef user, CFStringRef host)
{
  assert(CFEqual(key, CFSTR("AntiBandingHz")) && CFEqual(domain, CFSTR("com.unixnu.PianoCamera.Extension")));
  assert(CFEqual(user, kCFPreferencesAnyUser) && CFEqual(host, kCFPreferencesAnyHost));
  ++fixtureWrites;
  if (fixtureWritable) fixtureOverride = (__bridge id)value;
}

#define CFPreferencesCopyValue fixtureCopy
#define CFPreferencesSetValue fixtureSet
#define CFPreferencesSynchronize(domain, user, host) fixtureWritable
