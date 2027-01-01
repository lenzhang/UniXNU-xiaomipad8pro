// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
//
// Bridge between PianoUnlockMechanism.mm (AuthorizationPlugin) and SwiftUI Liquid Glass views.
// Adapted from GuangYiDing/OPPO-Pad-Mini-macOS-Release OPDUnlockBridge.h (see NOTICE).

#pragma once

#import <Cocoa/Cocoa.h>

NS_ASSUME_NONNULL_BEGIN

#ifdef __cplusplus
extern "C" {
#endif

typedef void (^PianoUnlockVerifyCallback)(BOOL ok,
                                          NSString * _Nullable errorCode,
                                          uint32_t failCount,
                                          uint32_t cooldownRemaining,
                                          uint32_t triesUntilNextLock,
                                          BOOL forceNativePassword);

typedef void (^PianoUnlockStatusCallback)(NSString *jsonStatus);

typedef void (^PianoUnlockOskCallback)(BOOL oskActive,
                                       BOOL oskAvailable,
                                       BOOL keyboardCoverAttached);

// The view comes retained (Unmanaged.passRetained): ARC releases it with the window.
// Create the fullscreen Liquid Glass PIN & 3x3 Pattern unlock root view for SecurityAgentHelper-arm64.
NSView *PianoCreateUnlockRootView(
    NSString *initialStatusJson,
    void (^onVerifyPin)(NSString *pin, PianoUnlockVerifyCallback done),
    void (^onVerifyPattern)(NSString *pattern, PianoUnlockVerifyCallback done),
    void (^onVerifyNative)(NSString *username, NSString *password, PianoUnlockVerifyCallback done),
    void (^onUpdatePrefs)(NSString *defaultMode, NSString *handedness, BOOL hidePattern),
    void (^onFetchStatus)(PianoUnlockStatusCallback done),
    void (^onSetOskVisible)(BOOL visible, PianoUnlockOskCallback _Nullable done)
) NS_RETURNS_RETAINED;

// A picture of that view for LockCover.h: it takes no touch and no key, and its clock moves with the notification PianoLockCoverClock.
NSView *PianoCreateLockCover(NSString *statusJson) NS_RETURNS_RETAINED;

// Face unlock's pill (PianoFaceHud.swift), retained like the view above; STATE is one of PianoFaceWait.h's. Main thread only.
NSView *PianoCreateFaceHud(void (^onLook)(void)) NS_RETURNS_RETAINED;
void PianoSetFaceHud(NSView *hud, int32_t state);

#ifdef __cplusplus
}
#endif

NS_ASSUME_NONNULL_END
