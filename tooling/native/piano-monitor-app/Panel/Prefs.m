// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "Prefs.h"

const double kErhaiRefreshChoices[kErhaiRefreshChoiceCount] = { 1.0, 2.0, 5.0, 10.0 };

static const struct {
    __unsafe_unretained NSString *key;
    BOOL on;
} kFlags[ErhaiFlagCount] = {
    [ErhaiFlagBarCpu] = { @"ShowCPU", YES },
    [PianoBarClock] = { @"showCPU", YES },
    [PianoBarGPU] = { @"showGPU", YES },
    [PianoBarSkin] = { @"showTemp", YES },
    [ErhaiFlagBarMemory] = { @"ShowMemory", YES },
    [ErhaiFlagBarNetwork] = { @"ShowBarNetwork", YES },
    [ErhaiFlagBarPower] = { @"showPower", YES },
    [ErhaiFlagBarPowerOnBattery] = { @"ShowPowerOnBattery", NO },
    [ErhaiFlagBarNetDualStacked] = { @"BarNetDualStacked", NO },
    [ErhaiFlagReverseMouse] = { @"ReverseMouseScroll", NO },
    [ErhaiFlagReverseTrackpad] = { @"ReverseTrackpadScroll", NO },
};
static NSString *const kRefreshKey = @"closedPollIntervalSeconds";
static const double kRefreshDefault = 2.0;
static NSString *const kInBarPrefix = @"BarControl.";

@implementation ErhaiPrefStore {
    NSUserDefaults *_defaults;
    NSDictionary<NSString *, id> *_registered;
    ErhaiPrefs _prefs;
}

- (instancetype)initWithProfileDefaults:(NSDictionary<NSString *, id> *)profileDefaults {
    self = [super init];
    if (!self) return nil;
    _defaults = [NSUserDefaults standardUserDefaults];
    NSMutableDictionary *registered = [NSMutableDictionary dictionary];
    for (NSUInteger i = 0; i < ErhaiFlagCount; ++i) registered[kFlags[i].key] = @(kFlags[i].on);
    registered[kRefreshKey] = @(kRefreshDefault);
    [registered addEntriesFromDictionary:profileDefaults];
    _registered = [registered copy];
    [_defaults registerDefaults:_registered];
    [self load];
    return self;
}

- (void)load {
    for (NSUInteger i = 0; i < ErhaiFlagCount; ++i) _prefs.flags[i] = [_defaults boolForKey:kFlags[i].key];
    double sec = [_defaults doubleForKey:kRefreshKey];
    _prefs.refreshSec = isfinite(sec) && sec >= 1 ? sec : kRefreshDefault;
}

- (void)write:(id)value forKey:(NSString *)key fallback:(id)fallback {
    if ([(_registered[key] ?: fallback) isEqual:value]) {
        [_defaults removeObjectForKey:key];
    } else {
        [_defaults setObject:value forKey:key];
    }
}

- (void)save:(ErhaiPrefs)prefs {
    for (NSUInteger i = 0; i < ErhaiFlagCount; ++i) {
        if (prefs.flags[i] != _prefs.flags[i]) [self write:@(prefs.flags[i]) forKey:kFlags[i].key fallback:nil];
    }
    if (prefs.refreshSec != _prefs.refreshSec) [self write:@(prefs.refreshSec) forKey:kRefreshKey fallback:nil];
    [self load];
}

- (BOOL)controlInBar:(NSString *)identifier {
    return [_defaults boolForKey:[kInBarPrefix stringByAppendingString:identifier]];
}

- (void)setControl:(NSString *)identifier inBar:(BOOL)shown {
    [self write:@(shown) forKey:[kInBarPrefix stringByAppendingString:identifier] fallback:@NO];
}

- (void)reset {
    for (NSString *key in _defaults.dictionaryRepresentation) {
        if ([key hasPrefix:kInBarPrefix]) [_defaults removeObjectForKey:key];
    }
    for (NSUInteger i = 0; i < ErhaiFlagReverseMouse; ++i) [_defaults removeObjectForKey:kFlags[i].key];
    [_defaults removeObjectForKey:kRefreshKey];
    [self load];
}

@end
