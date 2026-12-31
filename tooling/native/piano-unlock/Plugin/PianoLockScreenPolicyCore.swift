// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
//
// Pure, zero-AppKit lock-screen policy, grace-period & sleep-hold state machine,
// and Xiaomi Pad 8 Pro (11.2" 3200x2136 Retina) touch geometry calculations.
// Shared between PianoUnlock.bundle and host-side Swift unit tests.
// Adapted from GuangYiDing/OPPO-Pad-Mini-macOS-Release OPDLockScreenPolicyCore.swift (see NOTICE).

import CoreGraphics
import Foundation

public let kPianoPreferNativeAquaLockScreenKey = "com.unixnu.piano.unlock.preferNativeAquaLockScreen"

public enum PianoLockScreenPreference {
    public static func isNativeAquaPreferred(in defaults: UserDefaults = .standard) -> Bool {
        defaults.bool(forKey: kPianoPreferNativeAquaLockScreenKey)
    }

    public static func setNativeAquaPreferred(_ enabled: Bool, in defaults: UserDefaults = .standard) {
        defaults.set(enabled, forKey: kPianoPreferNativeAquaLockScreenKey)
    }
}

/// Pure UI presentation state for PianoUnlock settings cards (e.g., PianoMonitor).
public struct PianoUnlockCardPresentation: Equatable, Sendable {
    public let subtitleText: String
    public let showsNativeAquaLockToggle: Bool

    public init(subtitleText: String, showsNativeAquaLockToggle: Bool) {
        self.subtitleText = subtitleText
        self.showsNativeAquaLockToggle = showsNativeAquaLockToggle
    }

    public static func resolve(
        daemonReachable: Bool,
        authdbEnabled: Bool,
        pinEnabled: Bool,
        patternEnabled: Bool,
        defaultMode: String,
        pinLength: Int,
        preferNativeAquaLockScreen: Bool
    ) -> PianoUnlockCardPresentation {
        guard daemonReachable else {
            return PianoUnlockCardPresentation(
                subtitleText: "后台服务未连接",
                showsNativeAquaLockToggle: false
            )
        }
        guard authdbEnabled else {
            let subtitle = (pinEnabled || patternEnabled) ? "已配置 · 未启用" : "未配置"
            return PianoUnlockCardPresentation(
                subtitleText: subtitle,
                showsNativeAquaLockToggle: false
            )
        }
        if preferNativeAquaLockScreen {
            return PianoUnlockCardPresentation(
                subtitleText: "原生 Aqua 锁屏",
                showsNativeAquaLockToggle: true
            )
        }
        let modeName = defaultMode == "pattern" ? "九宫格手势" : "\(pinLength) 位 PIN"
        return PianoUnlockCardPresentation(
            subtitleText: "已启用 · \(modeName)",
            showsNativeAquaLockToggle: true
        )
    }
}

/// Xiaomi Pad 8 Pro 11.2-inch 3200x2136 (3:2, 345 PPI) Retina touch sizing across all five
/// DisplayProductID-756e6b6e exact-eighth HiDPI modes (1800x1202, 1600x1068, 1400x935, 1200x801, 1000x668)
/// in both landscape and portrait orientations.
public enum PianoDisplayGeometry {
    public static let nativeLongPx: CGFloat = 3200.0
    public static let nativeShortPx: CGFloat = 2136.0

    public static func effectiveScale(for size: CGSize) -> CGFloat {
        let shortSide = min(size.width, size.height)
        guard shortSide > 1.0 else { return 2.0 }
        return max(1.0, min(4.0, nativeShortPx / shortSide))
    }

    /// Physical PIN button diameter >= 14.5 mm (~200 native px) across all HiDPI scales.
    public static func pinKeyDiameter(for size: CGSize) -> CGFloat {
        let isLandscape = size.width >= size.height
        let physicalTarget = max(72.0, min(104.0, 204.0 / effectiveScale(for: size)))
        if isLandscape {
            return min(physicalTarget, max(68.0, (size.height - 236.0) / 4.7))
        }
        return min(physicalTarget, max(74.0, (size.width - 128.0) / 3.9))
    }

    /// Physical 3x3 Pattern grid side >= 52 mm (~720 native px) across all HiDPI scales.
    public static func patternGridSize(for size: CGSize) -> CGFloat {
        let isLandscape = size.width >= size.height
        let physicalGrid = max(276.0, min(372.0, 720.0 / effectiveScale(for: size)))
        if isLandscape {
            return max(240.0, min(physicalGrid, size.height - 240.0))
        }
        return max(240.0, min(physicalGrid, size.width - 80.0))
    }
}

/// Where the PIN pad's keys are: three columns and four rows, 0 in the middle of the last one. The view places the keys by these
/// numbers and PianoPinSlide finds them by the same ones.
public struct PianoPinPadLayout: Equatable, Sendable {
    /// A sliding finger enters a key inside this circle, a quarter of the way to the next key (30 of 120 pt, 4.4 mm, at 1600x1068).
    /// The lane between two neighbours is then as wide as a circle, for 1->3 in an arc; the straight lines 1->6 and 1->8 pass the
    /// keys beside them at 0.45 of the way, 1->0 at 0.32.
    public static let innerShare: CGFloat = 0.25

    public let keyDiameter: CGFloat
    public let columnGap: CGFloat
    public let rowGap: CGFloat

    public init(keyDiameter: CGFloat, columnGap: CGFloat, rowGap: CGFloat) {
        self.keyDiameter = keyDiameter
        self.columnGap = columnGap
        self.rowGap = rowGap
    }

    public static func lockScreen(for size: CGSize) -> PianoPinPadLayout {
        let gap: CGFloat = size.width >= size.height ? 18 : 22
        return PianoPinPadLayout(keyDiameter: PianoDisplayGeometry.pinKeyDiameter(for: size), columnGap: gap, rowGap: gap)
    }

    public var size: CGSize {
        CGSize(width: 3 * keyDiameter + 2 * columnGap, height: 4 * keyDiameter + 3 * rowGap)
    }

    public var innerRadius: CGFloat { (keyDiameter + min(columnGap, rowGap)) * Self.innerShare }

    public func center(column: Int, row: Int) -> CGPoint {
        CGPoint(x: keyDiameter / 2 + CGFloat(column) * (keyDiameter + columnGap),
                y: keyDiameter / 2 + CGFloat(row) * (keyDiameter + rowGap))
    }

    public func center(of digit: Int) -> CGPoint {
        digit == 0 ? center(column: 1, row: 3) : center(column: (digit - 1) % 3, row: (digit - 1) / 3)
    }
}

/// One finger on the PIN pad, from the digit it went down on to its lift: a tap, or one line over the PIN's digits.
public struct PianoPinSlide: Equatable, Sendable {
    public let start: CGPoint                      // where the finger went down
    public private(set) var digits: [Int] = []     // entered by this finger, in order
    public private(set) var finger: CGPoint
    public private(set) var held: Int?             // the key it is on; it counts again only after the finger left the whole key
    public private(set) var spent = false          // the PIN is full or input was refused: nothing more until the finger lifts

    public init(start: CGPoint) {
        self.start = start
        finger = start
    }

    /// The finger went down on a key, which counts at once. `room`: how many digits may still be entered, 0 while input is refused.
    public mutating func down(on digit: Int, room: Int) -> [Int] {
        enter([digit], room: room)
    }

    /// The finger moved in a straight line since the last sample. Returns the digits whose inner circle it met on the way, in order.
    public mutating func move(to point: CGPoint, room: Int, on pad: PianoPinPadLayout) -> [Int] {
        let from = finger
        finger = point
        guard !spent else { return [] }
        let met = (0...9).compactMap { digit -> (at: CGFloat, digit: Int)? in
            guard digit != held, let at = Self.entry(from, point, pad.center(of: digit), pad.innerRadius) else { return nil }
            return (at, digit)
        }
        let entered = enter(met.sorted { $0.at < $1.at }.map(\.digit), room: room)
        if let key = held {
            let center = pad.center(of: key)
            if hypot(point.x - center.x, point.y - center.y) > pad.keyDiameter / 2 { held = nil }
        }
        return entered
    }

    private mutating func enter(_ met: [Int], room: Int) -> [Int] {
        let entered = Array(met.prefix(max(0, room)))
        digits += entered
        spent = entered.count >= room
        held = spent ? nil : entered.last ?? held
        return entered
    }

    /// How far along a->b (0...1) the line comes into the circle; nil when it does not.
    private static func entry(_ a: CGPoint, _ b: CGPoint, _ center: CGPoint, _ radius: CGFloat) -> CGFloat? {
        let dx = b.x - a.x, dy = b.y - a.y
        let ax = a.x - center.x, ay = a.y - center.y
        let outside = ax * ax + ay * ay - radius * radius
        if outside <= 0 { return 0 }
        let length = dx * dx + dy * dy
        let toward = -(ax * dx + ay * dy)
        let root = toward * toward - length * outside
        guard toward > 0, root >= 0 else { return nil }
        let at = (toward - root.squareRoot()) / length
        return at <= 1 ? at : nil
    }
}

/// Verified snapshot of the current Aqua CGSession lock state.
public enum PianoSessionLockSnapshot: Equatable, Sendable {
    case valid(onConsole: Bool, screenIsLocked: Bool)
    case unknown

    public static func fromCGSessionDictionary(_ dict: [String: Any]?) -> PianoSessionLockSnapshot {
        guard let dict else { return .unknown }

        let onConsole: Bool
        if let b = dict["kCGSSessionOnConsoleKey"] as? Bool {
            onConsole = b
        } else if let i = dict["kCGSSessionOnConsoleKey"] as? Int {
            onConsole = (i != 0)
        } else {
            return .unknown
        }

        let screenIsLocked: Bool
        if let rawLocked = dict["CGSSessionScreenIsLocked"] {
            if let b = rawLocked as? Bool {
                screenIsLocked = b
            } else if let i = rawLocked as? Int {
                screenIsLocked = (i != 0)
            } else {
                return .unknown
            }
        } else {
            if let rawLoginDone = dict["kCGSessionLoginDoneKey"] {
                if let b = rawLoginDone as? Bool {
                    if !b { return .unknown }
                } else if let i = rawLoginDone as? Int {
                    if i == 0 { return .unknown }
                } else {
                    return .unknown
                }
            }
            screenIsLocked = false
        }

        return .valid(onConsole: onConsole, screenIsLocked: screenIsLocked)
    }
}

public enum PianoLockCycleDecision: String, Equatable, Sendable {
    case loginWindowPianoUnlock
    case nativeAqua
}

public enum PianoLockCyclePhase: String, Equatable, Sendable {
    case pending
    case confirmed
}

public enum PianoLockAction: Equatable, Sendable {
    case callSwitchToLoginWindow
    case callLockScreenImmediate
    case noop
}

public struct PianoLockTransition: Equatable, Sendable {
    public let action: PianoLockAction
    public let cycleID: UInt64?

    public init(action: PianoLockAction, cycleID: UInt64? = nil) {
        self.action = action
        self.cycleID = cycleID
    }
}

public enum PianoNativeCycleReconcileOutcome: Equatable, Sendable {
    case unchanged
    case clearedStaleConfirmed(cycleID: UInt64)
    case rolledBackTimedOutPending(cycleID: UInt64)
    case confirmedTimedOutPending(cycleID: UInt64)
}

/// Holds SACSwitchToLoginWindow() back during an announced system sleep until display wake
/// so a console session switch never aborts system sleep.
public struct PianoSleepSwitchHold: Sendable {
    public static let limit: Double = 60
    private var announced: Double?
    private var waiting = false

    public init() {}

    public mutating func willSleep(now: Double) { announced = now }

    public mutating func holds(now: Double) -> Bool {
        guard let since = announced, now - since < Self.limit else { return false }
        waiting = true
        return true
    }

    public mutating func unlocked() { waiting = false }

    public mutating func displayIsBack() -> Bool {
        defer { announced = nil; waiting = false }
        return waiting
    }
}

/// Pure Lock Screen password grace-period gate (mirrors PianoUnlockCore.h evaluateLockGrace).
public enum PianoGraceDecision: Equatable, Sendable {
    case noop
    case waitGrace(remainingSec: Int)
    case deferUntilWake
    case switchNow

    public static func evaluate(
        authdbEnabled: Bool,
        preferNativeAqua: Bool,
        onConsole: Bool,
        screenIsLocked: Bool,
        displayAsleep: Bool,
        askForPassword: Bool,
        keybagLocked: Bool?,
        gracePeriodSec: Int,
        lockedElapsedSec: Int
    ) -> PianoGraceDecision {
        guard authdbEnabled, !preferNativeAqua, onConsole, screenIsLocked, askForPassword else {
            return .noop
        }
        let clampedGrace = max(0, gracePeriodSec)
        let clampedElapsed = max(0, lockedElapsedSec)

        if let kbLocked = keybagLocked {
            if !kbLocked {
                if clampedGrace == 0 {
                    // Immediate lock setting
                } else if clampedElapsed < clampedGrace {
                    return .waitGrace(remainingSec: clampedGrace - clampedElapsed)
                } else if displayAsleep {
                    return .deferUntilWake
                } else {
                    return .waitGrace(remainingSec: 1)
                }
            }
        } else if clampedElapsed < clampedGrace {
            return .waitGrace(remainingSec: clampedGrace - clampedElapsed)
        }

        if displayAsleep {
            return .deferUntilWake
        }
        return .switchNow
    }
}

/// Pure lock-screen cycle state machine.
public struct PianoLockScreenCycleState: Sendable {
    public private(set) var frozenDecision: PianoLockCycleDecision?
    public private(set) var phase: PianoLockCyclePhase?
    public private(set) var activeCycleID: UInt64?
    public private(set) var pendingConfirmTimedOut: Bool

    private var nextCycleID: UInt64 = 1

    public init() {
        self.frozenDecision = nil
        self.phase = nil
        self.activeCycleID = nil
        self.pendingConfirmTimedOut = false
    }

    private mutating func allocateCycle(
        decision: PianoLockCycleDecision,
        phase: PianoLockCyclePhase
    ) -> UInt64 {
        let id = nextCycleID
        nextCycleID &+= 1
        if nextCycleID == 0 { nextCycleID = 1 }
        frozenDecision = decision
        self.phase = phase
        activeCycleID = id
        pendingConfirmTimedOut = false
        return id
    }

    public static func resolveDecision(
        authdbEnabled: Bool,
        preferNativeAqua: Bool
    ) -> PianoLockCycleDecision {
        if preferNativeAqua { return .nativeAqua }
        return authdbEnabled ? .loginWindowPianoUnlock : .nativeAqua
    }

    @discardableResult
    public mutating func reconcileNativeCycle(
        snapshot: PianoSessionLockSnapshot
    ) -> PianoNativeCycleReconcileOutcome {
        guard case .valid(let onConsole, let screenIsLocked) = snapshot,
              frozenDecision == .nativeAqua,
              let currentID = activeCycleID else {
            return .unchanged
        }

        if phase == .pending && pendingConfirmTimedOut {
            if screenIsLocked || !onConsole {
                phase = .confirmed
                pendingConfirmTimedOut = false
                return .confirmedTimedOutPending(cycleID: currentID)
            }
            _ = rollbackPending(cycleID: currentID)
            return .rolledBackTimedOutPending(cycleID: currentID)
        }

        if phase == .confirmed && onConsole && !screenIsLocked {
            frozenDecision = nil
            phase = nil
            activeCycleID = nil
            pendingConfirmTimedOut = false
            return .clearedStaleConfirmed(cycleID: currentID)
        }

        return .unchanged
    }

    @discardableResult
    public mutating func clearStaleConfirmedNativeCycleIfUnlocked(
        snapshot: PianoSessionLockSnapshot
    ) -> UInt64? {
        guard frozenDecision == .nativeAqua, phase == .confirmed else { return nil }
        if case .clearedStaleConfirmed(let staleID) = reconcileNativeCycle(snapshot: snapshot) {
            return staleID
        }
        return nil
    }

    public mutating func beginTriggerLockScreen(
        snapshot: PianoSessionLockSnapshot,
        authdbEnabled: Bool,
        preferNativeAqua: Bool
    ) -> PianoLockTransition {
        _ = reconcileNativeCycle(snapshot: snapshot)
        if case .valid(let onConsole, _) = snapshot, !onConsole {
            return PianoLockTransition(action: .noop)
        }
        if frozenDecision != nil {
            return PianoLockTransition(action: .noop)
        }
        if case .valid(true, true) = snapshot {
            return beginSwitchFromNativeLock(
                snapshot: snapshot,
                authdbEnabled: authdbEnabled,
                preferNativeAqua: preferNativeAqua,
                freezeNativeAqua: true
            )
        }
        let decision = Self.resolveDecision(
            authdbEnabled: authdbEnabled,
            preferNativeAqua: preferNativeAqua
        )
        let id = allocateCycle(decision: decision, phase: .pending)
        switch decision {
        case .loginWindowPianoUnlock:
            return PianoLockTransition(action: .callSwitchToLoginWindow, cycleID: id)
        case .nativeAqua:
            return PianoLockTransition(action: .callLockScreenImmediate, cycleID: id)
        }
    }

    public mutating func beginSwitchFromNativeLock(
        snapshot: PianoSessionLockSnapshot,
        authdbEnabled: Bool,
        preferNativeAqua: Bool,
        freezeNativeAqua: Bool = true,
        allowClearStaleConfirmedNative: Bool = false
    ) -> PianoLockTransition {
        if allowClearStaleConfirmedNative {
            _ = reconcileNativeCycle(snapshot: snapshot)
        }
        if case .valid(let onConsole, _) = snapshot, !onConsole {
            return PianoLockTransition(action: .noop)
        }
        if frozenDecision != nil {
            if freezeNativeAqua && phase == .pending {
                if case .valid(true, false) = snapshot {
                    // Ignore delayed echo while snapshot still reports unlocked
                } else {
                    phase = .confirmed
                    pendingConfirmTimedOut = false
                }
            }
            return PianoLockTransition(action: .noop)
        }
        let decision = Self.resolveDecision(
            authdbEnabled: authdbEnabled,
            preferNativeAqua: preferNativeAqua
        )
        switch decision {
        case .loginWindowPianoUnlock:
            let id = allocateCycle(decision: .loginWindowPianoUnlock, phase: .pending)
            return PianoLockTransition(action: .callSwitchToLoginWindow, cycleID: id)
        case .nativeAqua:
            if freezeNativeAqua {
                _ = allocateCycle(decision: .nativeAqua, phase: .confirmed)
            }
            return PianoLockTransition(action: .noop)
        }
    }

    @discardableResult
    public mutating func rollbackPending(cycleID: UInt64) -> PianoLockCycleDecision? {
        guard activeCycleID == cycleID, phase == .pending else { return nil }
        let prev = frozenDecision
        frozenDecision = nil
        phase = nil
        activeCycleID = nil
        pendingConfirmTimedOut = false
        return prev
    }

    @discardableResult
    public mutating func confirmOrRollbackPending(
        cycleID: UInt64,
        snapshot: PianoSessionLockSnapshot
    ) -> PianoLockCycleDecision? {
        guard activeCycleID == cycleID, phase == .pending else { return nil }
        guard case .valid(let onConsole, let screenIsLocked) = snapshot else {
            pendingConfirmTimedOut = true
            return nil
        }
        if screenIsLocked || !onConsole {
            phase = .confirmed
            pendingConfirmTimedOut = false
            return nil
        }
        return rollbackPending(cycleID: cycleID)
    }

    @discardableResult
    public mutating func resetCycle(
        onlyDecision: PianoLockCycleDecision? = nil
    ) -> PianoLockCycleDecision? {
        guard let prev = frozenDecision else { return nil }
        if let onlyDecision, prev != onlyDecision { return nil }
        frozenDecision = nil
        phase = nil
        activeCycleID = nil
        pendingConfirmTimedOut = false
        return prev
    }
}
