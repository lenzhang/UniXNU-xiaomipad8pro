// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// Adapted from userland/camera-extension/ErhaiCameraExtension.m (see NOTICE).
#pragma once
#import <Foundation/Foundation.h>

#define kPianoCameraDomain CFSTR("com.unixnu.PianoCamera.Extension")

static NSString *pianoSystemCountryCode(void)
{
  // Running under _cmiodalassistants: read system-wide /Library/Preferences/.GlobalPreferences before daemon locale.
  CFPropertyListRef country = CFPreferencesCopyValue(CFSTR("Country"), kCFPreferencesAnyApplication,
                                                     kCFPreferencesAnyUser, kCFPreferencesAnyHost);
  if (country) {
    NSString *cc = (CFGetTypeID(country) == CFStringGetTypeID()) ? [(__bridge NSString *)country copy] : nil;
    CFRelease(country);
    if (cc.length == 2) return cc;
  }
  CFPropertyListRef localeId = CFPreferencesCopyValue(CFSTR("AppleLocale"), kCFPreferencesAnyApplication,
                                                      kCFPreferencesAnyUser, kCFPreferencesAnyHost);
  if (localeId) {
    NSString *ident = (CFGetTypeID(localeId) == CFStringGetTypeID()) ? [(__bridge NSString *)localeId copy] : nil;
    CFRelease(localeId);
    if (ident.length) {
      NSString *cc = [[NSLocale localeWithLocaleIdentifier:ident] objectForKey:NSLocaleCountryCode];
      if (cc.length == 2) return cc;
    }
  }
  return [[NSLocale autoupdatingCurrentLocale] objectForKey:NSLocaleCountryCode];
}

static NSNumber *pianoAntiBandingOverride(void)
{
  // Explicit system-wide override: /Library/Preferences/com.unixnu.PianoCamera.Extension.plist (AntiBandingHz: 0, 50, or 60).
  CFPropertyListRef pref = CFPreferencesCopyValue(CFSTR("AntiBandingHz"), kPianoCameraDomain,
                                                  kCFPreferencesAnyUser, kCFPreferencesAnyHost);
  if (pref) {
    double v = -1;
    const BOOL exact = CFGetTypeID(pref) == CFNumberGetTypeID() &&
                       CFNumberGetValue((CFNumberRef)pref, kCFNumberDoubleType, &v);
    CFRelease(pref);
    if (exact && (v == 0 || v == 50 || v == 60)) return @((uint32_t)v);
  }
  return nil;
}

static uint32_t pianoPreferredAntiBandingHz(void)
{
  NSNumber *override = pianoAntiBandingOverride();
  if (override) return override.unsignedIntValue;
  NSString *cc = pianoSystemCountryCode();
  if (cc) {
    // Regions on 60 Hz AC mains (IEC World Plugs reference); default 50 Hz elsewhere.
    static NSSet<NSString *> *hz60 = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
      hz60 = [NSSet setWithObjects:
          @"US", @"CA", @"MX", @"TW", @"KR", @"PH", @"BR", @"CO", @"PE", @"VE", @"SA",
          @"PA", @"CR", @"DO", @"EC", @"GT", @"HN", @"NI", @"PR", @"SV", @"TT", @"JM",
          @"BS", @"BB", @"BM", @"BZ", @"GY", @"SR", @"GU", @"VI", @"AS", @"MP", @"FM",
          @"MH", @"PW", nil];
    });
    if ([hz60 containsObject:cc.uppercaseString]) return 60u;
  }
  return 50u;
}
