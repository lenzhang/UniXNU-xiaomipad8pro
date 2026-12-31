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
//   8. The PIN pad crossed in one line (PianoPinPadLayout, PianoPinSlide)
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
        testPinSlide()

        if failures > 0 {
            fputs("FAILED: lock_screen_policy_swift_test (\(failures) failures)\n", stderr)
            exit(1)
        }
        print("PASS: piano-unlock lock_screen_policy_swift_test (8/8 suites: preference + 3200x2136-geometry + grace-period + sleep-hold + session-snapshot + cycle-reconcile + card-ui-state + pin-slide)")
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

        // All 5 DisplayProductID-756e6b6e exact-eighth HiDPI logical modes in landscape & portrait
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

    /// The digits one finger enters that goes down on `first` and passes the points in straight lines, `step` pt between two samples.
    private static func slide(_ pad: PianoPinPadLayout, _ first: Int, _ points: [CGPoint], step: CGFloat, room: Int = 8) -> [Int] {
        var slide = PianoPinSlide(start: pad.center(of: first))
        var entered = slide.down(on: first, room: room)
        for point in points {
            let from = slide.finger
            let samples = max(1, Int((hypot(point.x - from.x, point.y - from.y) / step).rounded(.up)))
            for i in 1...samples {
                let t = CGFloat(i) / CGFloat(samples)
                let to = CGPoint(x: from.x + (point.x - from.x) * t, y: from.y + (point.y - from.y) * t)
                entered += slide.move(to: to, room: room - entered.count, on: pad)
            }
        }
        check(entered == slide.digits, "the slide keeps what it entered")
        return entered
    }

    private static func testPinSlide() {
        let sizes = [(1800, 1202), (1600, 1068), (1400, 935), (1200, 801), (1000, 668)].flatMap { [CGSize(width: $0.0, height: $0.1), CGSize(width: $0.1, height: $0.0)] }
        let pads = sizes.map(PianoPinPadLayout.lockScreen(for:)) + [PianoPinPadLayout(keyDiameter: 66, columnGap: 18, rowGap: 12)]
        for pad in pads {
            func at(_ digits: Int...) -> [CGPoint] { digits.map(pad.center(of:)) }
            func off(_ digit: Int, _ x: CGFloat, _ y: CGFloat) -> CGPoint {   // in key diameters from a key's middle
                let c = pad.center(of: digit)
                return CGPoint(x: c.x + x * pad.keyDiameter, y: c.y + y * pad.keyDiameter)
            }
            // Fine samples, and a swipe so fast that whole keys lie between two of them
            for step in [3, 40, 5000] as [CGFloat] {
                check(slide(pad, 1, at(3), step: step) == [1, 2, 3], "a straight line enters what it crosses, in order (\(step))")
                check(slide(pad, 3, at(1), step: step) == [3, 2, 1], "and backwards (\(step))")
                check(slide(pad, 2, at(0), step: step) == [2, 5, 8, 0], "0 is reached (\(step))")
                check(slide(pad, 1, at(5, 9), step: step) == [1, 5, 9], "a diagonal (\(step))")
                for (a, b) in [(1, 6), (1, 8), (3, 4), (3, 8), (9, 2), (7, 6), (4, 0), (6, 0), (1, 0), (3, 0)] {
                    check(slide(pad, a, at(b), step: step) == [a, b], "\(a)->\(b) passes between the other keys (\(step))")
                }
                check(slide(pad, 1, [off(2, -0.5, 0.58), off(2, 0.5, 0.58)] + at(3), step: step) == [1, 3], "1->3 in an arc below the 2 (\(step))")
                check(slide(pad, 1, [off(1, 0.4, -0.7), off(3, -0.4, -0.7)] + at(3), step: step) == [1, 3], "1->3 in an arc above the 2 (\(step))")
                check(slide(pad, 1, [off(1, -0.7, 0)] + at(1, 2, 3), step: step) == [1, 1, 2, 3], "a digit twice: leave the key and come back (\(step))")
            }
            check(slide(pad, 5, [off(5, 0.45, 0), off(5, 0, 0.45), off(5, -0.45, 0)] + at(5), step: 2) == [5],
                  "a finger that stays on its key enters it once")
            check(slide(pad, 1, [off(2, -0.4, 0), off(2, -0.4, 0.4)], step: 2) == [1], "the edge of a key is not enough while sliding")
            check(slide(pad, 9, [pad.center(column: 2, row: 3), pad.center(column: 0, row: 3)], step: 4) == [9, 0],
                  "the keys beside the 0 are no digits")
            check(pad.size.width >= pad.center(of: 3).x + pad.keyDiameter / 2 - 0.01 && pad.size.height >= pad.center(of: 0).y + pad.keyDiameter / 2 - 0.01,
                  "the keys lie inside the pad")

            // The PIN is full: the rest of the slide is ignored, also when there is room again (a wrong PIN clears) before the lift
            var full = PianoPinSlide(start: pad.center(of: 1))
            check(full.down(on: 1, room: 4) == [1] && full.held == 1 && !full.spent, "down enters at once")
            check(full.move(to: pad.center(of: 3), room: 3, on: pad) == [2, 3] && !full.spent, "two more")
            check(full.move(to: pad.center(of: 9), room: 1, on: pad) == [6] && full.spent && full.held == nil, "the last digit ends the slide")
            check(full.move(to: pad.center(of: 7), room: 4, on: pad).isEmpty && full.digits == [1, 2, 3, 6], "nothing more until the lift")
            var next = PianoPinSlide(start: pad.center(of: 7))
            check(next.down(on: 7, room: 4) == [7], "the next finger enters again")

            // Refused at the start or on the way (cooldown, a running check, native password only, unlocked): room is 0
            var refused = PianoPinSlide(start: pad.center(of: 1))
            check(refused.down(on: 1, room: 0).isEmpty && refused.spent, "refused")
            check(refused.move(to: pad.center(of: 3), room: 4, on: pad).isEmpty, "a refused finger enters nothing later")
            var stopped = PianoPinSlide(start: pad.center(of: 1))
            _ = stopped.down(on: 1, room: 4)
            check(stopped.move(to: off(1, 0.1, 0), room: 0, on: pad).isEmpty && stopped.spent, "refused on the way")
            check(stopped.move(to: pad.center(of: 3), room: 4, on: pad).isEmpty, "and until the lift")
        }
        let pad = PianoPinPadLayout.lockScreen(for: CGSize(width: 1600, height: 1068))
        check(pad.keyDiameter == 102 && pad.innerRadius == 30, "30 pt at 1600x1068")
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
