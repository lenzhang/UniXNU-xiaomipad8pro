// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
//
// Host-side real-source Swift unit tests for PianoLockScreenPolicyCore.swift:
//   1. Default-off native-Aqua preference & UserDefaults toggle round-trip
//   2. Xiaomi Pad 8 Pro (11.2" 3200x2136 Retina) touch geometry across all 5 HiDPI modes
//   3. macOS Lock Screen password grace-period decision matrix (PianoGraceDecision)
//   4. Sleep-announcement switch hold (PianoSleepSwitchHold)
//   5. CGSession dictionary snapshot parsing (.valid vs .unknown)
//   6. Lock-screen cycle routing, freeze, rollback, & stale-cycle reconciliation
//   7. PianoUnlockCardPresentation UI presentation matrix
// Adapted from GuangYiDing/OPPO-Pad-Mini-macOS-Release tests/lock_screen_policy_swift_test.swift (see NOTICE).

import CoreGraphics
import Foundation

private var failures = 0

private func check(_ cond: Bool, _ msg: String, file: StaticString = #file, line: UInt = #line) {
    if !cond {
        fputs("FAIL [\(file):\(line)]: \(msg)\n", stderr)
        failures += 1
    }
}

@main
struct PianoLockScreenPolicySwiftTest {
    static func main() {
        testPreferenceDefaultAndToggle()
        testPianoRetinaTouchGeometry()
        testGracePeriodMatrix()
        testSleepHoldsTheSwitch()
        testSessionSnapshotParsing()
        testDecisionMatrixAndCycleReconciliation()
        testUnlockCardPresentation()

        if failures > 0 {
            fputs("FAILED: lock_screen_policy_swift_test (\(failures) failures)\n", stderr)
            exit(1)
        }
        print("PASS: piano-unlock lock_screen_policy_swift_test (7/7 suites: preference + 3200x2136-geometry + grace-period + sleep-hold + session-snapshot + cycle-reconcile + card-ui-state)")
    }

    private static func testPreferenceDefaultAndToggle() {
        check(
            kPianoPreferNativeAquaLockScreenKey == "com.unixnu.piano.unlock.preferNativeAquaLockScreen",
            "preference key constant mismatch"
        )

        let suiteName = "com.unixnu.piano.unlock.test.\(UUID().uuidString)"
        guard let defaults = UserDefaults(suiteName: suiteName) else {
            check(false, "failed to create isolated UserDefaults suite")
            return
        }
        defer { defaults.removePersistentDomain(forName: suiteName) }

        check(!PianoLockScreenPreference.isNativeAquaPreferred(in: defaults),
              "native Aqua lock preference must default to false")

        PianoLockScreenPreference.setNativeAquaPreferred(true, in: defaults)
        check(PianoLockScreenPreference.isNativeAquaPreferred(in: defaults),
              "preference toggle on must persist true")

        PianoLockScreenPreference.setNativeAquaPreferred(false, in: defaults)
        check(!PianoLockScreenPreference.isNativeAquaPreferred(in: defaults),
              "preference toggle off must persist false")
    }

    private static func testPianoRetinaTouchGeometry() {
        check(PianoDisplayGeometry.nativeLongPx == 3200.0 && PianoDisplayGeometry.nativeShortPx == 2136.0,
              "Xiaomi Pad 8 Pro native 3200x2136 constants")

        // All 5 DisplayProductID-8750 exact-eighth HiDPI logical modes in landscape & portrait
        let modes: [(CGFloat, CGFloat)] = [
            (1800, 1202),
            (1600, 1068),
            (1400, 935),
            (1200, 801),
            (1000, 668),
        ]

        for (longPt, shortPt) in modes {
            for size in [CGSize(width: longPt, height: shortPt), CGSize(width: shortPt, height: longPt)] {
                let scale = PianoDisplayGeometry.effectiveScale(for: size)
                check(scale >= 1.7 && scale <= 3.3, "effectiveScale out of range for \(size): \(scale)")

                let keyDia = PianoDisplayGeometry.pinKeyDiameter(for: size)
                check(keyDia >= 68.0 && keyDia <= 104.0,
                      "PIN button diameter must stay large & unclipped for \(size): got \(keyDia)")
                check(keyDia * 4.0 + 60.0 < size.height,
                      "4 rows of PIN keys must fit inside screen height for \(size)")

                let gridSz = PianoDisplayGeometry.patternGridSize(for: size)
                check(gridSz >= 240.0 && gridSz <= 372.0,
                      "3x3 Pattern grid must stay touch-friendly for \(size): got \(gridSz)")
                check(gridSz + 180.0 < size.height && gridSz + 64.0 <= size.width,
                      "3x3 Pattern grid must fit cleanly inside screen bounds for \(size)")
            }
        }
    }

    private static func testGracePeriodMatrix() {
        // Unconfigured -> noop
        check(PianoGraceDecision.evaluate(
            authdbEnabled: false, preferNativeAqua: false, onConsole: true, screenIsLocked: true,
            displayAsleep: false, askForPassword: true, keybagLocked: true, gracePeriodSec: 0, lockedElapsedSec: 10
        ) == .noop, "unconfigured must noop")

        // Inside 60s grace window -> waitGrace(40)
        check(PianoGraceDecision.evaluate(
            authdbEnabled: true, preferNativeAqua: false, onConsole: true, screenIsLocked: true,
            displayAsleep: false, askForPassword: true, keybagLocked: false, gracePeriodSec: 60, lockedElapsedSec: 20
        ) == .waitGrace(remainingSec: 40), "active grace window must wait remaining seconds")

        // Grace expired while panel asleep -> deferUntilWake
        check(PianoGraceDecision.evaluate(
            authdbEnabled: true, preferNativeAqua: false, onConsole: true, screenIsLocked: true,
            displayAsleep: true, askForPassword: true, keybagLocked: true, gracePeriodSec: 60, lockedElapsedSec: 65
        ) == .deferUntilWake, "expired grace while asleep must defer until display wakes")

        // Grace expired & awake -> switchNow
        check(PianoGraceDecision.evaluate(
            authdbEnabled: true, preferNativeAqua: false, onConsole: true, screenIsLocked: true,
            displayAsleep: false, askForPassword: true, keybagLocked: true, gracePeriodSec: 60, lockedElapsedSec: 65
        ) == .switchNow, "expired grace & awake must switch immediately")
    }

    private static func testSleepHoldsTheSwitch() {
        var h = PianoSleepSwitchHold()
        check(!h.holds(now: 100), "lock without sleep switches at once")
        check(!h.displayIsBack(), "nothing queued")
        h.willSleep(now: 200)
        check(h.holds(now: 200.1), "sleep announcement holds console switch")
        check(h.displayIsBack(), "switch fires once display wakes")
        check(!h.displayIsBack(), "fires only once")
        h.willSleep(now: 300)
        _ = h.holds(now: 300.1)
        h.unlocked()
        check(!h.displayIsBack(), "unlocked during grace clears queued switch")
        h.willSleep(now: 500)
        check(!h.holds(now: 560), "expired >60s announcement does not hold later locks")
    }

    private static func testSessionSnapshotParsing() {
        let unlocked = PianoSessionLockSnapshot.valid(onConsole: true, screenIsLocked: false)
        let locked = PianoSessionLockSnapshot.valid(onConsole: true, screenIsLocked: true)
        let offConsole = PianoSessionLockSnapshot.valid(onConsole: false, screenIsLocked: false)

        check(PianoSessionLockSnapshot.fromCGSessionDictionary(nil) == .unknown, "nil -> .unknown")
        check(PianoSessionLockSnapshot.fromCGSessionDictionary([:]) == .unknown, "empty -> .unknown")
        check(PianoSessionLockSnapshot.fromCGSessionDictionary(["kCGSSessionOnConsoleKey": true]) == unlocked,
              "onConsole=true -> unlocked")
        check(PianoSessionLockSnapshot.fromCGSessionDictionary(["kCGSSessionOnConsoleKey": 0]) == offConsole,
              "onConsole=0 -> offConsole")
        check(PianoSessionLockSnapshot.fromCGSessionDictionary([
            "kCGSSessionOnConsoleKey": 1,
            "CGSSessionScreenIsLocked": 1,
        ]) == locked, "int locked -> locked")
        check(PianoSessionLockSnapshot.fromCGSessionDictionary([
            "kCGSSessionOnConsoleKey": true,
            "kCGSessionLoginDoneKey": 0,
        ]) == .unknown, "loginDone=0 -> .unknown")
    }

    private static func testDecisionMatrixAndCycleReconciliation() {
        let unlocked = PianoSessionLockSnapshot.valid(onConsole: true, screenIsLocked: false)
        let locked = PianoSessionLockSnapshot.valid(onConsole: true, screenIsLocked: true)
        let away = PianoSessionLockSnapshot.valid(onConsole: false, screenIsLocked: false)

        check(PianoLockScreenCycleState.resolveDecision(authdbEnabled: true, preferNativeAqua: false) == .loginWindowPianoUnlock,
              "authdb=true + preferNative=false -> PianoUnlock")
        check(PianoLockScreenCycleState.resolveDecision(authdbEnabled: true, preferNativeAqua: true) == .nativeAqua,
              "authdb=true + preferNative=true -> nativeAqua")
        check(PianoLockScreenCycleState.resolveDecision(authdbEnabled: false, preferNativeAqua: false) == .nativeAqua,
              "authdb=false -> nativeAqua")

        var state = PianoLockScreenCycleState()
        let first = state.beginTriggerLockScreen(snapshot: unlocked, authdbEnabled: true, preferNativeAqua: false)
        check(first.action == .callSwitchToLoginWindow && state.frozenDecision == .loginWindowPianoUnlock,
              "active trigger switches to loginWindowPianoUnlock")
        check(state.beginTriggerLockScreen(snapshot: locked, authdbEnabled: false, preferNativeAqua: true).action == .noop,
              "duplicate trigger during frozen cycle is noop")
        check(state.resetCycle(onlyDecision: .nativeAqua) == nil, "native-only reset preserves PianoUnlock cycle")
        check(state.resetCycle() == .loginWindowPianoUnlock, "full reset clears PianoUnlock cycle")

        // Pending native timeout & rollback / confirmation
        let n1 = state.beginTriggerLockScreen(snapshot: unlocked, authdbEnabled: true, preferNativeAqua: true)
        if let id1 = n1.cycleID {
            check(state.confirmOrRollbackPending(cycleID: id1, snapshot: .unknown) == nil && state.pendingConfirmTimedOut,
                  ".unknown marks timeout without premature rollback")
            check(state.reconcileNativeCycle(snapshot: unlocked) == .rolledBackTimedOutPending(cycleID: id1),
                  "unlocked snapshot rolls back timed-out pending cycle")
        }

        let n2 = state.beginTriggerLockScreen(snapshot: unlocked, authdbEnabled: true, preferNativeAqua: true)
        if let id2 = n2.cycleID {
            check(state.confirmOrRollbackPending(cycleID: id2, snapshot: away) == nil && state.phase == .confirmed,
                  "away snapshot confirms cycle")
            check(state.clearStaleConfirmedNativeCycleIfUnlocked(snapshot: unlocked) == id2,
                  "unlocked snapshot clears stale confirmed native cycle")
        }
    }

    private static func testUnlockCardPresentation() {
        let offline = PianoUnlockCardPresentation.resolve(
            daemonReachable: false, authdbEnabled: true, pinEnabled: true, patternEnabled: true,
            defaultMode: "pin", pinLength: 6, preferNativeAquaLockScreen: false
        )
        check(offline.subtitleText == "后台服务未连接" && !offline.showsNativeAquaLockToggle, "offline card state")

        let unconfigured = PianoUnlockCardPresentation.resolve(
            daemonReachable: true, authdbEnabled: false, pinEnabled: false, patternEnabled: false,
            defaultMode: "pin", pinLength: 4, preferNativeAquaLockScreen: false
        )
        check(unconfigured.subtitleText == "未配置" && !unconfigured.showsNativeAquaLockToggle, "unconfigured card state")

        let configuredOff = PianoUnlockCardPresentation.resolve(
            daemonReachable: true, authdbEnabled: false, pinEnabled: true, patternEnabled: false,
            defaultMode: "pin", pinLength: 6, preferNativeAquaLockScreen: false
        )
        check(configuredOff.subtitleText == "已配置 · 未启用" && !configuredOff.showsNativeAquaLockToggle, "configured-off card state")

        let pin6 = PianoUnlockCardPresentation.resolve(
            daemonReachable: true, authdbEnabled: true, pinEnabled: true, patternEnabled: true,
            defaultMode: "pin", pinLength: 6, preferNativeAquaLockScreen: false
        )
        check(pin6.subtitleText == "已启用 · 6 位 PIN" && pin6.showsNativeAquaLockToggle, "6-digit PIN card state")

        let pattern = PianoUnlockCardPresentation.resolve(
            daemonReachable: true, authdbEnabled: true, pinEnabled: true, patternEnabled: true,
            defaultMode: "pattern", pinLength: 4, preferNativeAquaLockScreen: false
        )
        check(pattern.subtitleText == "已启用 · 九宫格手势" && pattern.showsNativeAquaLockToggle, "pattern card state")
    }
}
