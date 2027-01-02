// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for PianoMonitor Unified Liquid Glass Control Center Core,
// ProMotion 60/120/144Hz mode matching, Touch/OSK/Unlock state bridges, and
// 6-Screen First-Boot "hello / 你好" Touch Onboarding guardrails & navigation.

import CoreGraphics
import Darwin
import AppKit

@main
struct OnboardingAndControlCenterTests {
  static func main() throws {
    testOnboardingGuardrails()
    try testOnboardingNavigatorGeometryAndPersistence()
    testProMotionModeSelection()
    testTouchOskAndUnlockModels()
    testReduceTransparencyBridge()
    print("PASS onboarding guardrails, 6-step navigator, ProMotion presets, Touch/OSK/Unlock core, Reduce Transparency bridge")
  }

  static func testOnboardingGuardrails() {
    // 1. Normal first-login interactive console user (uid 501) -> MUST auto-present once
    precondition(PianoOnboardingLaunchPolicy.shouldAutoPresent(
      uid: 501,
      euid: 501,
      username: "user",
      sessionOnConsole: true,
      sessionScreenLocked: false,
      environment: [:],
      skipDefault: false,
      automatedGuiTestRunning: false,
      completedVersion: 0
    ) == true)

    // 2. Completed once (completedVersion == currentVersion) -> MUST NOT auto-present again
    precondition(PianoOnboardingLaunchPolicy.shouldAutoPresent(
      uid: 501,
      euid: 501,
      username: "user",
      sessionOnConsole: true,
      sessionScreenLocked: false,
      environment: [:],
      skipDefault: false,
      automatedGuiTestRunning: false,
      completedVersion: PianoOnboardingLaunchPolicy.currentVersion
    ) == false)

    // 3. LoginWindow / root / system accounts (uid < 500 or euid < 500 or _windowserver) -> NEVER auto-present
    for (u, eu, name) in [(0 as uid_t, 0 as uid_t, "root"),
                          (88 as uid_t, 88 as uid_t, "_windowserver"),
                          (248 as uid_t, 248 as uid_t, "_mbsetupuser"),
                          (501 as uid_t, 0 as uid_t, "user"),
                          (501 as uid_t, 501 as uid_t, "_daemon")] {
      precondition(PianoOnboardingLaunchPolicy.shouldAutoPresent(
        uid: u,
        euid: eu,
        username: name,
        sessionOnConsole: true,
        sessionScreenLocked: false,
        environment: [:],
        skipDefault: false,
        automatedGuiTestRunning: false,
        completedVersion: 0
      ) == false)
    }

    // 4. Off-console or locked screen -> NEVER auto-present
    precondition(PianoOnboardingLaunchPolicy.shouldAutoPresent(
      uid: 501, euid: 501, username: "user",
      sessionOnConsole: false, sessionScreenLocked: false,
      environment: [:], skipDefault: false, automatedGuiTestRunning: false, completedVersion: 0
    ) == false)
    precondition(PianoOnboardingLaunchPolicy.shouldAutoPresent(
      uid: 501, euid: 501, username: "user",
      sessionOnConsole: true, sessionScreenLocked: true,
      environment: [:], skipDefault: false, automatedGuiTestRunning: false, completedVersion: 0
    ) == false)

    // 4b. Asked for by hand (menu replay, --onboarding): the same hard limits, whatever was completed before
    func may(_ uid: uid_t = 501, _ euid: uid_t = 501, _ name: String = "user", console: Bool = true, locked: Bool = false,
             env: [String: String] = [:]) -> Bool {
      PianoOnboardingLaunchPolicy.mayPresent(uid: uid, euid: euid, username: name, sessionOnConsole: console,
                                             sessionScreenLocked: locked, environment: env)
    }
    precondition(may())
    precondition(!may(0, 0, "root") && !may(88, 88, "_windowserver") && !may(499, 499) && !may(501, 0))
    precondition(!may(console: false) && !may(locked: true))
    precondition(!may(env: ["PIANO_SKIP_ONBOARDING": "1"]) && may(env: ["PIANO_SKIP_ONBOARDING": "0"]))
    // 4c. Started over SSH -> NEVER, by itself or asked for
    for key in ["SSH_CONNECTION", "SSH_CLIENT", "SSH_TTY"] {
      precondition(!may(env: [key: "192.0.2.1 50000 192.0.2.2 22"]))
      precondition(PianoOnboardingLaunchPolicy.shouldAutoPresent(
        uid: 501, euid: 501, username: "user", sessionOnConsole: true, sessionScreenLocked: false,
        environment: [key: "x"], skipDefault: false, automatedGuiTestRunning: false, completedVersion: 0
      ) == false)
    }

    // 5. PIANO_SKIP_ONBOARDING=1 / true / yes or skipDefault -> NEVER auto-present
    for truthy in ["1", "true", "TRUE", "yes", "on"] {
      precondition(PianoOnboardingLaunchPolicy.shouldAutoPresent(
        uid: 501, euid: 501, username: "user",
        sessionOnConsole: true, sessionScreenLocked: false,
        environment: ["PIANO_SKIP_ONBOARDING": truthy],
        skipDefault: false, automatedGuiTestRunning: false, completedVersion: 0
      ) == false)
    }
    // PIANO_SKIP_ONBOARDING=0 allows onboarding
    precondition(PianoOnboardingLaunchPolicy.shouldAutoPresent(
      uid: 501, euid: 501, username: "user",
      sessionOnConsole: true, sessionScreenLocked: false,
      environment: ["PIANO_SKIP_ONBOARDING": "0"],
      skipDefault: false, automatedGuiTestRunning: false, completedVersion: 0
    ) == true)
    precondition(PianoOnboardingLaunchPolicy.shouldAutoPresent(
      uid: 501, euid: 501, username: "user",
      sessionOnConsole: true, sessionScreenLocked: false,
      environment: [:],
      skipDefault: true, automatedGuiTestRunning: false, completedVersion: 0
    ) == false)

    // 6. Automated GUI test / CI / clivm / XCTest markers -> NEVER auto-present
    for envKey in PianoOnboardingLaunchPolicy.automationEnvNames {
      precondition(PianoOnboardingLaunchPolicy.shouldAutoPresent(
        uid: 501, euid: 501, username: "user",
        sessionOnConsole: true, sessionScreenLocked: false,
        environment: [envKey: "1"],
        skipDefault: false, automatedGuiTestRunning: false, completedVersion: 0
      ) == false)
    }
    precondition(PianoOnboardingLaunchPolicy.shouldAutoPresent(
      uid: 501, euid: 501, username: "user",
      sessionOnConsole: true, sessionScreenLocked: false,
      environment: [:],
      skipDefault: false, automatedGuiTestRunning: true, completedVersion: 0
    ) == false)
  }

  static func testOnboardingNavigatorGeometryAndPersistence() throws {
    // 6-screen sequence: hello -> unlock -> touch -> keyboard -> displayPower -> bootOta
    var nav = PianoOnboardingNavigator()
    precondition(nav.steps.count == 6)
    precondition(nav.currentStep == .hello && !nav.canGoBack && nav.canGoNext)
    precondition(nav.goNext() && nav.currentStep == .unlock && nav.currentStep.isOptionalStep && nav.lastDirection == 1)
    precondition(nav.goNext() && nav.currentStep == .touch)
    precondition(nav.goNext() && nav.currentStep == .keyboard)
    precondition(nav.goNext() && nav.currentStep == .displayPower)
    precondition(nav.goNext() && nav.currentStep == .bootOta && !nav.canGoNext)
    precondition(!nav.goNext() && nav.currentStep == .bootOta)
    precondition(nav.goBack() && nav.currentStep == .displayPower && nav.lastDirection == -1)
    precondition(nav.jump(to: .touch) && nav.currentStep == .touch && nav.lastDirection == -1)
    precondition(nav.jump(to: .bootOta) && nav.currentStep == .bootOta && nav.lastDirection == 1)

    // Step CLI parser
    precondition(PianoOnboardingLaunchPolicy.parseStepArgument("hello") == .hello)
    precondition(PianoOnboardingLaunchPolicy.parseStepArgument("trackpad") == .touch)
    precondition(PianoOnboardingLaunchPolicy.parseStepArgument("osk") == .keyboard)
    precondition(PianoOnboardingLaunchPolicy.parseStepArgument("promotion") == .displayPower)
    precondition(PianoOnboardingLaunchPolicy.parseStepArgument("pin") == .unlock)
    precondition(PianoOnboardingLaunchPolicy.parseStepArgument("ota") == .bootOta)
    precondition((1...6).map { PianoOnboardingLaunchPolicy.parseStepArgument("\($0)") } == PianoOnboardingStep.defaultSequence)
    // A tablet whose owner finished the guide before the lock moved to its second page does not see it again after an update
    precondition(PianoOnboardingLaunchPolicy.currentVersion == 1)

    // Responsive window geometry in landscape & portrait
    let land = CGRect(x: 0, y: 0, width: 1600, height: 1040)
    let lf = PianoOnboardingWindowGeometry.targetFrame(for: land)
    precondition(land.contains(lf) && lf.width == 760 && lf.height == 560)
    precondition(abs(lf.midX - land.midX) <= 1.0 && abs(lf.midY - land.midY) <= 1.0)

    let port = CGRect(x: 0, y: 0, width: 853, height: 1250)
    let pf = PianoOnboardingWindowGeometry.targetFrame(for: port)
    precondition(port.contains(pf) && pf.width == 620 && pf.height == 680)

    // Shared JSON persistence round-trip
    let tmp = FileManager.default.temporaryDirectory.appendingPathComponent("piano-onb-\(UUID().uuidString)")
    defer { try? FileManager.default.removeItem(at: tmp) }
    let fileURL = PianoOnboardingSharedState.defaultFileURL(homeDirectory: tmp)
    precondition(PianoOnboardingSharedState.load(from: fileURL) == nil)
    let saved = PianoOnboardingSharedState(completedVersion: 1, completedAtEpochSec: 1_798_000_000)
    try PianoOnboardingSharedState.save(saved, to: fileURL)
    precondition(PianoOnboardingSharedState.load(from: fileURL) == saved)
  }

  static func testProMotionModeSelection() {
    precondition(PianoProMotionCore.nearestPreset(forRefreshHz: 60.0) == .power60)
    precondition(PianoProMotionCore.nearestPreset(forRefreshHz: 90.02) == .smooth90)
    precondition(PianoProMotionCore.nearestPreset(forRefreshHz: 119.98) == .balanced120)
    precondition(PianoProMotionCore.nearestPreset(forRefreshHz: 144.0) == .max144)
    // Why a panel runs at less than the rate chosen: the pen, the size (2307 rows at 144 Hz, 2403 at "More Space"), or neither
    func why(_ hz: Double, _ chosen: Int?, _ rows: Int = 2136, _ most: Double? = 2307, pen: Bool = false, saver: Bool = false) -> PianoRateReason? {
      let l = PianoProMotionCore.lowered(measuredHz: hz, chosenHz: chosen, rows: rows, mostRows: most, penInUse: pen, saver: saver)
      precondition(l == nil || l?.chosen.rawValue == chosen)
      return l?.reason
    }
    precondition(why(119.98, 144, pen: true) == .pen && why(119.98, 144, 2136, nil, pen: true) == .pen)
    for (inUse, hz, chosen) in [(false, 119.98, 144), (true, 119.98, 120), (true, 119.98, nil), (true, 143.9, 144), (true, 60.0, 144), (true, 119.98, 75)] as [(Bool, Double, Int?)] {
      precondition(why(hz, chosen, pen: inUse) == nil)
    }
    precondition(why(119.98, 144, 2403) == .size && why(119.98, 144, 2403, pen: true) == .size && why(90, 120, 2403, 2300) == .size)
    precondition(why(119.98, 144, 2307) == nil && why(119.98, 144, 2308) == .size)
    precondition(why(143.9, 144, 2403) == nil && why(119.98, 120, 2403) == nil && why(119.98, nil, 2403) == nil && why(119.98, 144, 2403, nil) == nil)

    // Low Power Mode: its 60 Hz under any other reason; not a 60 of the user's own, nor while the panel is not there yet
    precondition(why(60, 144, saver: true) == .saver && why(60, 90, saver: true) == .saver && why(60, 144, 2403, pen: true, saver: true) == .saver)
    precondition(why(60, 60, saver: true) == nil && why(119.98, 120, saver: true) == nil && why(119.98, 144, pen: true, saver: true) == .pen)

    let modes: [PianoDisplayModeCandidate] = [
      // 1600x1068 HiDPI (2.0x of 3200x2136)
      .init(width: 1600, height: 1068, pixelWidth: 3200, pixelHeight: 2136, refreshRate: 144.0),
      .init(width: 1600, height: 1068, pixelWidth: 3200, pixelHeight: 2136, refreshRate: 120.0),
      .init(width: 1600, height: 1068, pixelWidth: 3200, pixelHeight: 2136, refreshRate: 60.0),
      // Non-HiDPI 1600x1068 duplicate (must NOT be chosen when HiDPI 3200x2136 exists!)
      .init(width: 1600, height: 1068, pixelWidth: 1600, pixelHeight: 1068, refreshRate: 60.0),
      // Different logical scale 1280x854
      .init(width: 1280, height: 854, pixelWidth: 2560, pixelHeight: 1708, refreshRate: 120.0),
    ]
    precondition(PianoProMotionCore.selectModeIndex(
      candidates: modes,
      currentWidth: 1600, currentHeight: 1068,
      currentPixelWidth: 3200, currentPixelHeight: 2136,
      targetHz: 60
    ) == 2)
    precondition(PianoProMotionCore.selectModeIndex(
      candidates: modes,
      currentWidth: 1600, currentHeight: 1068,
      currentPixelWidth: 3200, currentPixelHeight: 2136,
      targetHz: 120
    ) == 1)
    precondition(PianoProMotionCore.selectModeIndex(
      candidates: modes,
      currentWidth: 1600, currentHeight: 1068,
      currentPixelWidth: 3200, currentPixelHeight: 2136,
      targetHz: 144
    ) == 0)
    // One button for each rate at the current size, and none for a rate only another size has.
    func presets(_ m: [PianoDisplayModeCandidate], _ w: Int, _ h: Int) -> [PianoRefreshPreset] {
      PianoProMotionCore.presets(candidates: m, currentWidth: w, currentHeight: h, currentPixelWidth: 2 * w, currentPixelHeight: 2 * h)
    }
    precondition(presets(modes, 1600, 1068) == [.power60, .balanced120, .max144])
    precondition(presets(modes, 1280, 854) == [.balanced120])
    let ninety = PianoDisplayModeCandidate(width: 1600, height: 1068, pixelWidth: 3200, pixelHeight: 2136, refreshRate: 90.0)
    precondition(presets(modes + [ninety], 1600, 1068) == [.power60, .smooth90, .balanced120, .max144])
    precondition(presets([], 1600, 1068).isEmpty)
  }

  static func testTouchOskAndUnlockModels() {
    // Touch mode: machdep.piano_touch_mode (0 = direct touch, 1 = full-screen virtual trackpad)
    precondition(PianoTouchModeBridge.sysctlName == "machdep.piano_touch_mode")
    precondition(PianoTouchMode.direct.rawValue == 0)
    precondition(PianoTouchMode.trackpad.rawValue == 1)
    precondition(PianoTouchMode.fromSysctlInt(0) == .direct)
    precondition(PianoTouchMode.fromSysctlInt(1) == .trackpad)
    precondition(PianoTouchMode.fromText("direct") == .direct)
    precondition(PianoTouchMode.fromText("trackpad") == .trackpad)
    precondition(PianoTouchMode.fromText("4") == .trackpad)
    precondition(PianoTouchMode.direct.toggled == .trackpad)
    precondition(PianoTouchMode.trackpad.toggled == .direct)

    // OSK layout mode + distributed notification userInfo contract (string "mode" + "modeName" + numeric index)
    for (mode, expectedStr, expectedIdx) in [
      (PianoOskLayoutMode.docked, "docked", 0),
      (PianoOskLayoutMode.split, "split", 1),
      (PianoOskLayoutMode.floating, "floating", 2),
    ] {
      precondition(PianoOskLayoutMode.fromText(expectedStr) == mode)
      let info = PianoOskModeBridge.notificationUserInfo(for: mode)
      precondition((info["mode"] as? String) == expectedStr)
      precondition((info["modeName"] as? String) == expectedStr)
      precondition((info["index"] as? Int) == expectedIdx)
      precondition((info["modeIndex"] as? Int) == expectedIdx)
      precondition(PianoOskLayoutMode.fromUserInfo(info) == mode)
    }
    // String "mode"/"modeName" takes precedence over numeric index so enum order ambiguity is impossible
    precondition(PianoOskLayoutMode.fromUserInfo(["mode": "floating", "index": 0]) == .floating)
    // The same names as the keyboard's, which reads them in C
    let policy = try! String(contentsOfFile: "../../piano-osk/OskPolicy.h", encoding: .utf8)
    for (name, value) in [("DOMAIN", PianoOskModeBridge.oskDomain as String), ("KEY", PianoOskModeBridge.byHandKey as String), ("NAME", PianoOskModeBridge.byHandNotifyName)] {
      precondition(policy.contains("#define OSK_BY_HAND_\(name) \"\(value)\"\n"), name)
    }
    precondition(PianoOskLayoutMode.fromUserInfo(["modeName": "split", "modeIndex": 2]) == .split)
    precondition(PianoOskLayoutMode.fromNotifyState(0x100 | 0) == .docked)
    precondition(PianoOskLayoutMode.fromNotifyState(0x100 | 1) == .split)
    precondition(PianoOskLayoutMode.fromNotifyState(0x100 | 2) == .floating)

    // PianoUnlock socket probe order: /var/run/piano-unlock.sock first, fallback to /var/run/com.unixnu.piano-unlock.sock
    precondition(PianoUnlockBridge.socketPaths == [
      "/var/run/piano-unlock.sock",
      "/var/run/com.unixnu.piano-unlock.sock",
    ])
    testUnlockPrimaryAndFallbackSocketProbe()

    // Touch unlock snapshot JSON & dictionary parsing
    PianoL10n.overrideIsChinese = true
    defer { PianoL10n.overrideIsChinese = nil }
    let json = Data("{\"authdbEnabled\":true,\"pinEnabled\":true,\"patternEnabled\":false,\"defaultMode\":\"pin\"}".utf8)
    let snap = PianoUnlockSnapshot.parseJSON(json)!
    precondition(snap.isActive && snap.pinEnabled && !snap.patternEnabled)
    precondition(snap.subtitle.contains("PIN"))

    let both = PianoUnlockSnapshot.parseDictionary([
      "enabled": true,
      "hasPin": 1,
      "hasPattern": 1,
    ])
    precondition(both.isActive && both.pinEnabled && both.patternEnabled)
    precondition(both.subtitle.contains("手势"))
  }

  // Reads only: the setter would change this Mac's own desktop.
  static func testReduceTransparencyBridge() {
    precondition(PianoReduceTransparencyBridge.setterName == "UAReduceTransparencySetEnabled")
    precondition(PianoReduceTransparencyBridge.isAvailable)
    precondition(PianoReduceTransparencyBridge.read() == NSWorkspace.shared.accessibilityDisplayShouldReduceTransparency)
  }

  static func testUnlockPrimaryAndFallbackSocketProbe() {
    let dir = "/tmp/pu-\(getpid())"
    mkdir(dir, 0o700)
    defer {
      unlink("\(dir)/primary.sock")
      unlink("\(dir)/fallback.sock")
      rmdir(dir)
    }
    let primaryPath = "\(dir)/primary.sock"
    let fallbackPath = "\(dir)/fallback.sock"

    func serveOnce(at sockPath: String, reply: String) -> Thread {
      unlink(sockPath)
      let sfd = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
      precondition(sfd >= 0)
      var addr = sockaddr_un()
      addr.sun_family = sa_family_t(AF_UNIX)
      let bytes = Array(sockPath.utf8CString)
      withUnsafeMutableBytes(of: &addr.sun_path) { raw in
        for (i, c) in bytes.enumerated() { raw[i] = UInt8(bitPattern: c) }
      }
      let len = socklen_t(MemoryLayout<sockaddr_un>.size)
      let bound = withUnsafePointer(to: &addr) { ptr in
        ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { Darwin.bind(sfd, $0, len) }
      }
      precondition(bound == 0)
      precondition(Darwin.listen(sfd, 2) == 0)
      let t = Thread {
        let cfd = Darwin.accept(sfd, nil, nil)
        if cfd >= 0 {
          var req = [UInt8](repeating: 0, count: 128)
          _ = Darwin.recv(cfd, &req, req.count, 0)
          _ = reply.withCString { Darwin.send(cfd, $0, strlen($0), 0) }
          Darwin.close(cfd)
        }
        Darwin.close(sfd)
      }
      t.start()
      return t
    }

    // Case A: primary socket absent -> cleanly falls back to secondary socket
    _ = serveOnce(
      at: fallbackPath,
      reply: "{\"enabled\":true,\"pinEnabled\":false,\"patternEnabled\":true,\"defaultMode\":\"pattern\"}\n"
    )
    let fallbackSnap = PianoUnlockBridge.probe(
      socketPaths: [primaryPath, fallbackPath],
      statusFiles: [],
      plistPaths: [],
      includeHomePlist: false
    )
    precondition(fallbackSnap.isActive && !fallbackSnap.pinEnabled && fallbackSnap.patternEnabled)

    // Case B: both primary and fallback present -> probes primary first
    _ = serveOnce(
      at: primaryPath,
      reply: "{\"enabled\":true,\"pinEnabled\":true,\"patternEnabled\":false,\"defaultMode\":\"pin\"}\n"
    )
    let primarySnap = PianoUnlockBridge.probe(
      socketPaths: [primaryPath, fallbackPath],
      statusFiles: [],
      plistPaths: [],
      includeHomePlist: false
    )
    precondition(primarySnap.isActive && primarySnap.pinEnabled && !primarySnap.patternEnabled)
  }
}
