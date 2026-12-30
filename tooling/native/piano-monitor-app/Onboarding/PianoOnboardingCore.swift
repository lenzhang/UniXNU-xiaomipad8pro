// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// Copyright (c) 2026, Leo Zhang. All rights reserved.
//
// Pure Foundation/CoreGraphics core logic for Xiaomi Pad 8 Pro (piano) First-Boot Touch Onboarding.
// Adapted from GuangYiDing/OPPO-Pad-Mini-macOS-Release tools/tablet/OPDTouchControl/Onboarding/OPDOnboardingCore.swift.

import CoreGraphics
import Darwin
import Foundation

public enum PianoOnboardingStep: String, CaseIterable, Identifiable, Sendable {
  case hello
  case touch
  case keyboard
  case displayPower
  case unlock
  case bootOta

  public var id: String { rawValue }

  public static let defaultSequence: [PianoOnboardingStep] = [
    .hello,
    .touch,
    .keyboard,
    .displayPower,
    .unlock,
    .bootOta,
  ]

  public var isOptionalStep: Bool {
    self == .unlock
  }
}

public enum PianoOnboardingLaunchPolicy {
  public static let currentVersion: Int = 1
  public static let completedVersionKey = "PianoOnboardingCompletedVersion"
  public static let skipDefaultKey = "PianoSkipOnboarding"
  public static let skipEnvName = "PIANO_SKIP_ONBOARDING"

  public static let automationEnvNames: [String] = [
    "PIANO_GUI_TEST",
    "PIANO_AUTOMATION",
    "PIANO_HEADLESS",
    "CLIVM",
    "XCTestConfigurationFilePath",
    "CI",
    "GITHUB_ACTIONS",
  ]

  public static let automationMarkerPaths: [String] = [
    "/tmp/piano-gui-test.lock",
    "/private/var/run/piano-gui-checks.running",
  ]

  // sshd puts these in a session's environment: a monitor started over SSH is somebody's test, not a first login.
  public static let remoteEnvNames: [String] = ["SSH_CONNECTION", "SSH_CLIENT", "SSH_TTY"]

  public static func isTruthyEnv(_ raw: String?) -> Bool {
    guard let trimmed = raw?.trimmingCharacters(in: .whitespacesAndNewlines).lowercased(),
          !trimmed.isEmpty else {
      return false
    }
    return trimmed != "0" && trimmed != "false" && trimmed != "no" && trimmed != "off"
  }

  /// Where no onboarding window may open at all, asked for or not: the login window and system accounts, a session that is off the
  /// console or locked, a process started over SSH, and a run told to skip it.
  public static func mayPresent(
    uid: uid_t,
    euid: uid_t,
    username: String?,
    sessionOnConsole: Bool,
    sessionScreenLocked: Bool,
    environment: [String: String]
  ) -> Bool {
    if uid < 500 || euid < 500 { return false }
    if let name = username?.trimmingCharacters(in: .whitespacesAndNewlines),
       name == "root" || name.hasPrefix("_") {
      return false
    }
    if !sessionOnConsole || sessionScreenLocked { return false }
    if isTruthyEnv(environment[skipEnvName]) { return false }
    for key in remoteEnvNames where !(environment[key] ?? "").isEmpty { return false }
    return true
  }

  /// Strict guardrails:
  /// - NEVER auto-present at loginwindow or system accounts (`uid < 500` or `euid < 500`)
  /// - NEVER auto-present when off-console or screen-locked
  /// - NEVER auto-present when `PIANO_SKIP_ONBOARDING=1` or `PianoSkipOnboarding` default is set
  /// - NEVER auto-present when an automated GUI test / headless harness / CI is running
  /// - Auto-present ONCE per user on first login (`completedVersion < currentVersion`)
  public static func shouldAutoPresent(
    uid: uid_t,
    euid: uid_t,
    username: String?,
    sessionOnConsole: Bool,
    sessionScreenLocked: Bool,
    environment: [String: String],
    skipDefault: Bool,
    automatedGuiTestRunning: Bool,
    completedVersion: Int,
    currentVersion: Int = Self.currentVersion
  ) -> Bool {
    guard mayPresent(uid: uid, euid: euid, username: username, sessionOnConsole: sessionOnConsole,
                     sessionScreenLocked: sessionScreenLocked, environment: environment) else { return false }
    if skipDefault { return false }
    for key in automationEnvNames where isTruthyEnv(environment[key]) {
      return false
    }
    if automatedGuiTestRunning { return false }
    return completedVersion < currentVersion
  }

  public static func detectAutomatedGuiTest(fileManager fm: FileManager = .default) -> Bool {
    for p in automationMarkerPaths where fm.fileExists(atPath: p) {
      return true
    }
    var pids = [pid_t](repeating: 0, count: 8192)
    let listed = pids.withUnsafeMutableBytes { raw in
      proc_listallpids(raw.baseAddress, Int32(raw.count))   // a count of pids, not of bytes
    }
    for i in 0..<min(max(0, Int(listed)), pids.count) where pids[i] > 0 {
      var nameBuf = [CChar](repeating: 0, count: 64)
      if proc_name(pids[i], &nameBuf, UInt32(nameBuf.count)) > 0 {
        let name = String(cString: nameBuf)
        if name == "piano-gui-checks" || name == "clivm-guest-agent" {
          return true
        }
      }
    }
    return false
  }

  public static func parseStepArgument(_ raw: String?) -> PianoOnboardingStep? {
    guard let raw else { return nil }
    let key = raw.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
    if key.isEmpty { return nil }
    switch key {
    case "hello", "welcome", "0", "1": return .hello
    case "touch", "trackpad", "2": return .touch
    case "keyboard", "osk", "kbd", "3": return .keyboard
    case "display", "promotion", "power", "battery", "4": return .displayPower
    case "unlock", "pin", "pattern", "lock", "5": return .unlock
    case "boot", "ota", "update", "ready", "done", "6": return .bootOta
    default: return PianoOnboardingStep(rawValue: key)
    }
  }
}

public enum PianoOnboardingWindowGeometry {
  /// Computes a centered, non-clipping Liquid Glass onboarding window frame for Xiaomi Pad 8 Pro
  /// (11.2" 3:2 3200x2136 panel across all HiDPI scales in both landscape and portrait).
  public static func targetFrame(for visibleFrame: CGRect) -> CGRect {
    let isPortrait = visibleFrame.height > visibleFrame.width
    let targetW: CGFloat
    let targetH: CGFloat
    if isPortrait {
      targetW = min(max(visibleFrame.width - 32, 380), 620)
      targetH = min(max(visibleFrame.height - 52, 520), 680)
    } else {
      targetW = min(max(visibleFrame.width - 40, 580), 760)
      targetH = min(max(visibleFrame.height - 40, 470), 560)
    }
    let clampedW = min(targetW, max(visibleFrame.width - 16, 320))
    let clampedH = min(targetH, max(visibleFrame.height - 16, 320))
    let originX = round(visibleFrame.midX - clampedW * 0.5)
    let originY = round(visibleFrame.midY - clampedH * 0.5)
    return CGRect(x: originX, y: originY, width: round(clampedW), height: round(clampedH))
  }
}

public struct PianoOnboardingNavigator: Equatable, Sendable {
  public private(set) var steps: [PianoOnboardingStep]
  public private(set) var currentStep: PianoOnboardingStep
  public private(set) var lastDirection: Int = 1

  public init(steps: [PianoOnboardingStep] = PianoOnboardingStep.defaultSequence,
              initialStep: PianoOnboardingStep? = nil) {
    let safeSteps = steps.isEmpty ? PianoOnboardingStep.defaultSequence : steps
    self.steps = safeSteps
    if let initStep = initialStep, safeSteps.contains(initStep) {
      self.currentStep = initStep
    } else {
      self.currentStep = safeSteps[0]
    }
  }

  public var currentIndex: Int {
    steps.firstIndex(of: currentStep) ?? 0
  }

  public var canGoBack: Bool {
    currentIndex > 0
  }

  public var canGoNext: Bool {
    currentIndex + 1 < steps.count
  }

  @discardableResult
  public mutating func goNext() -> Bool {
    let idx = currentIndex
    guard idx + 1 < steps.count else { return false }
    lastDirection = 1
    currentStep = steps[idx + 1]
    return true
  }

  @discardableResult
  public mutating func goBack() -> Bool {
    let idx = currentIndex
    guard idx > 0 else { return false }
    lastDirection = -1
    currentStep = steps[idx - 1]
    return true
  }

  @discardableResult
  public mutating func jump(to target: PianoOnboardingStep) -> Bool {
    guard let targetIdx = steps.firstIndex(of: target) else { return false }
    let curIdx = currentIndex
    if targetIdx == curIdx { return false }
    lastDirection = targetIdx > curIdx ? 1 : -1
    currentStep = target
    return true
  }
}

public struct PianoOnboardingSharedState: Codable, Equatable, Sendable {
  public var completedVersion: Int
  public var completedAtEpochSec: Int64

  public init(completedVersion: Int, completedAtEpochSec: Int64) {
    self.completedVersion = completedVersion
    self.completedAtEpochSec = completedAtEpochSec
  }

  public static func defaultFileURL(homeDirectory: URL = FileManager.default.homeDirectoryForCurrentUser) -> URL {
    homeDirectory
      .appendingPathComponent("Library", isDirectory: true)
      .appendingPathComponent("Application Support", isDirectory: true)
      .appendingPathComponent("PianoMonitor", isDirectory: true)
      .appendingPathComponent("onboarding_state.json", isDirectory: false)
  }

  public static func save(_ state: PianoOnboardingSharedState, to url: URL) throws {
    let dir = url.deletingLastPathComponent()
    try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
    let encoder = JSONEncoder()
    encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
    let data = try encoder.encode(state)
    try data.write(to: url, options: .atomic)
  }

  public static func load(from url: URL) -> PianoOnboardingSharedState? {
    guard let data = try? Data(contentsOf: url) else { return nil }
    return try? JSONDecoder().decode(PianoOnboardingSharedState.self, from: data)
  }
}
