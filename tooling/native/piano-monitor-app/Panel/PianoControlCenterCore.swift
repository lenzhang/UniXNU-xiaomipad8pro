// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// Copyright (c) 2026, Leo Zhang. All rights reserved.
//
// Testable core models and hardware/IPC bridges for PianoMonitor's Unified Liquid Glass
// Control Center:
//   1. Touch Mode (Direct Touch <-> Virtual Trackpad via machdep.piano_touch_mode & com.unixnu.piano-touch.mode)
//   2. On-Screen Keyboard Layout (Docked / Split Thumb / Floating Mini via com.unixnu.piano-osk.mode)
//   3. Touch Lock Screen (piano-unlock status probe & PIN/Pattern settings launcher)
//   4. ProMotion Refresh Rate Presets (60Hz / 120Hz / 144Hz live CGDisplayMode + piano-panel-rate sync)
//   5. Smoothness First (macOS Reduce Transparency)
//   6. Auto-Rotate preference bridge (com.unixnu.piano-rotated)

import AppKit
import CoreFoundation
import CoreGraphics
import Darwin
import Foundation
import IOKit
import notify

// MARK: - Bilingual String Helper

public enum PianoL10n {
  public nonisolated(unsafe) static var overrideIsChinese: Bool? = nil

  public static var isChinese: Bool {
    if let ov = overrideIsChinese { return ov }
    let first = Locale.preferredLanguages.first?.lowercased() ?? "zh-hans"
    return first.hasPrefix("zh")
  }

  public static func s(en: String, zh: String) -> String {
    isChinese ? zh : en
  }
}

// MARK: - 1. Touch Mode (Direct Touch <-> Virtual Trackpad)

public enum PianoTouchMode: Int, CaseIterable, Identifiable, Sendable {
  case direct = 0
  case trackpad = 1

  public var id: Int { rawValue }

  public var rawString: String {
    switch self {
    case .direct: return "direct"
    case .trackpad: return "trackpad"
    }
  }

  public var title: String {
    switch self {
    case .direct: return PianoL10n.s(en: "Direct Touch", zh: "直触模式")
    case .trackpad: return PianoL10n.s(en: "Virtual Trackpad", zh: "虚拟触控板")
    }
  }

  /// Said on the screen when the glass changes to this mode (W-646): a user who did not mean to has to learn what happened and the way back.
  public var hint: (title: String, subtitle: String) {
    switch self {
    case .direct: return (PianoL10n.s(en: "Touch Screen Mode", zh: "触屏模式"), PianoL10n.s(en: "A finger taps what it touches", zh: "手指直接点按"))
    case .trackpad: return (PianoL10n.s(en: "Trackpad Mode", zh: "触控板模式"),
                            PianoL10n.s(en: "A finger moves the pointer. Double-tap with four fingers to leave", zh: "手指移动指针，四指连点两下退出"))
    }
  }

  public var symbolName: String {
    switch self {
    case .direct: return "hand.point.up.left.fill"
    case .trackpad: return "rectangle.and.hand.point.up.left.filled"
    }
  }

  public var toggled: PianoTouchMode {
    self == .direct ? .trackpad : .direct
  }

  public static func fromSysctlInt(_ val: Int) -> PianoTouchMode {
    val == 0 ? .direct : .trackpad
  }

  public static func fromText(_ raw: String?) -> PianoTouchMode? {
    guard let raw else { return nil }
    let clean = raw.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
    switch clean {
    case "0", "direct", "touch", "native":
      return .direct
    case "1", "4", "trackpad", "virtual", "virtual_trackpad", "pointer":
      return .trackpad
    default:
      if clean.contains("trackpad") { return .trackpad }
      if clean.contains("direct") { return .direct }
      return nil
    }
  }
}

public enum PianoTouchModeBridge {
  public static let notifyName = "com.unixnu.piano-touch.mode"
  public static let sysctlName = "machdep.piano_touch_mode"
  public static let prefDomain: CFString = "com.unixnu.piano-touch" as CFString
  public static let prefKey: CFString = "TouchMode" as CFString

  public static func read() -> PianoTouchMode {
    var intVal: Int32 = 0
    var intLen = MemoryLayout<Int32>.size
    if sysctlbyname(sysctlName, &intVal, &intLen, nil, 0) == 0, intLen == MemoryLayout<Int32>.size {
      return PianoTouchMode.fromSysctlInt(Int(intVal))
    }
    var strLen: Int = 0
    if sysctlbyname(sysctlName, nil, &strLen, nil, 0) == 0, strLen > 0, strLen < 256 {
      var buf = [CChar](repeating: 0, count: strLen + 1)
      if sysctlbyname(sysctlName, &buf, &strLen, nil, 0) == 0,
         let parsed = PianoTouchMode.fromText(String(cString: buf)) {
        return parsed
      }
    }
    CFPreferencesAppSynchronize(prefDomain)
    if let val = CFPreferencesCopyAppValue(prefKey, prefDomain) as? String,
       let parsed = PianoTouchMode.fromText(val) {
      return parsed
    }
    var token: Int32 = NOTIFY_TOKEN_INVALID
    if notify_register_check(notifyName, &token) == UInt32(NOTIFY_STATUS_OK), token != NOTIFY_TOKEN_INVALID {
      defer { notify_cancel(token) }
      var state: UInt64 = 0
      if notify_get_state(token, &state) == UInt32(NOTIFY_STATUS_OK), state != 0 {
        return (state & 0x1) == 0 ? .direct : .trackpad
      }
    }
    return .direct
  }

  public static func write(_ mode: PianoTouchMode) {
    CFPreferencesSetAppValue(prefKey, mode.rawString as CFString, prefDomain)
    CFPreferencesAppSynchronize(prefDomain)

    var v = Int32(mode.rawValue)
    _ = sysctlbyname(sysctlName, nil, nil, &v, MemoryLayout<Int32>.size)

    var token: Int32 = NOTIFY_TOKEN_INVALID
    if notify_register_check(notifyName, &token) == UInt32(NOTIFY_STATUS_OK), token != NOTIFY_TOKEN_INVALID {
      _ = notify_set_state(token, (1 << 8) | UInt64(mode.rawValue & 0x1))
      notify_cancel(token)
    }
    DistributedNotificationCenter.default().postNotificationName(
      Notification.Name(notifyName),
      object: nil,
      userInfo: [
        "mode": mode.rawString,
        "modeName": mode.rawString,
        "index": mode.rawValue,
        "modeIndex": mode.rawValue,
      ],
      deliverImmediately: true
    )
    notify_post(notifyName)
  }
}

// MARK: - 2. On-Screen Keyboard Layout Mode (com.unixnu.piano-osk.mode)

public enum PianoOskLayoutMode: Int, CaseIterable, Identifiable, Sendable {
  case docked = 0
  case split = 1
  case floating = 2

  public var id: Int { rawValue }

  public var rawString: String {
    switch self {
    case .docked: return "docked"
    case .split: return "split"
    case .floating: return "floating"
    }
  }

  public var shortTitle: String {
    switch self {
    case .docked: return PianoL10n.s(en: "Docked", zh: "自动停靠")
    case .split: return PianoL10n.s(en: "Split Thumb", zh: "分裂拇指")
    case .floating: return PianoL10n.s(en: "Floating Mini", zh: "悬浮迷你")
    }
  }

  public var symbolName: String {
    switch self {
    case .docked: return "keyboard"
    case .split: return "keyboard.onehanded.left"
    case .floating: return "pip"
    }
  }

  public static func fromText(_ raw: String?) -> PianoOskLayoutMode? {
    guard let raw else { return nil }
    switch raw.trimmingCharacters(in: .whitespacesAndNewlines).lowercased() {
    case "0", "docked", "auto", "bottom": return .docked
    case "1", "split", "thumb": return .split
    case "2", "floating", "mini", "float": return .floating
    default: return nil
    }
  }

  public static func fromNotifyState(_ state: UInt64) -> PianoOskLayoutMode {
    switch Int(state & 0x3) {
    case 1: return .split
    case 2: return .floating
    default: return .docked
    }
  }

  public static func fromUserInfo(_ userInfo: [AnyHashable: Any]?) -> PianoOskLayoutMode? {
    guard let userInfo else { return nil }
    // Prefer unambiguous string keys ("mode" / "modeName": "docked" | "split" | "floating") first.
    for key in ["mode", "modeName"] {
      if let str = userInfo[key] as? String,
         let parsed = fromText(str),
         str.rangeOfCharacter(from: .letters) != nil {
        return parsed
      }
    }
    for key in ["modeIndex", "index", "mode"] {
      if let num = userInfo[key] as? NSNumber,
         let mode = PianoOskLayoutMode(rawValue: num.intValue) {
        return mode
      }
      if let str = userInfo[key] as? String,
         let parsed = fromText(str) {
        return parsed
      }
    }
    return nil
  }
}

public enum PianoOskModeBridge {
  public static let notifyName = "com.unixnu.piano-osk.mode"
  public static let touchKeyboardDomain: CFString = "com.unixnu.piano.TouchKeyboard" as CFString
  public static let oskDomain: CFString = "com.unixnu.piano-osk" as CFString
  public static let layoutKey: CFString = "LayoutMode" as CFString
  public static let splitKey: CFString = "split" as CFString

  public static func notificationUserInfo(for mode: PianoOskLayoutMode) -> [String: Any] {
    [
      "mode": mode.rawString,
      "modeName": mode.rawString,
      "index": mode.rawValue,
      "modeIndex": mode.rawValue,
    ]
  }

  public static func read() -> PianoOskLayoutMode {
    CFPreferencesAppSynchronize(touchKeyboardDomain)
    CFPreferencesAppSynchronize(oskDomain)
    if let s = CFPreferencesCopyAppValue(layoutKey, touchKeyboardDomain) as? String,
       let parsed = PianoOskLayoutMode.fromText(s) {
      return parsed
    }
    if let s = CFPreferencesCopyAppValue(layoutKey, oskDomain) as? String,
       let parsed = PianoOskLayoutMode.fromText(s) {
      return parsed
    }
    var token: Int32 = NOTIFY_TOKEN_INVALID
    if notify_register_check(notifyName, &token) == UInt32(NOTIFY_STATUS_OK), token != NOTIFY_TOKEN_INVALID {
      defer { notify_cancel(token) }
      var state: UInt64 = 0
      if notify_get_state(token, &state) == UInt32(NOTIFY_STATUS_OK), state != 0 {
        return PianoOskLayoutMode.fromNotifyState(state)
      }
    }
    var hasSplit: DarwinBoolean = false
    let split = CFPreferencesGetAppBooleanValue(splitKey, touchKeyboardDomain, &hasSplit)
    if hasSplit.boolValue && split {
      return .split
    }
    return .docked
  }

  /// The keyboard reads the low four bits as its command (touch_parse_mode_state in piano-osk/TouchMini.h); the time above them
  /// only makes each state a new one.
  public static func modeState(_ mode: PianoOskLayoutMode, milliseconds: UInt64) -> UInt64 {
    (milliseconds << 4) | UInt64(mode.rawValue)
  }

  /// Lower the keyboard and keep its layout. The keyboard takes "collapsed" as a command; the panel's own observer does not know the
  /// word and reads the preferences, which this leaves as they are.
  public static let lowerUserInfo = ["mode": "collapsed", "modeName": "collapsed"]
  public static func lower() {
    DistributedNotificationCenter.default().postNotificationName(
      Notification.Name(notifyName), object: nil, userInfo: lowerUserInfo, deliverImmediately: true)
  }

  /// Whether the keyboard's menu bar icon alone raises it on the desktop. piano-osk reads it at its start and when the name is posted
  /// (OSK_BY_HAND_... in piano-osk/OskPolicy.h).
  public static let byHandKey: CFString = "byHand" as CFString
  public static let byHandNotifyName = "com.unixnu.piano-osk.by-hand"
  public static func readByHand() -> Bool {
    CFPreferencesAppSynchronize(oskDomain)
    return CFPreferencesGetAppBooleanValue(byHandKey, oskDomain, nil)
  }
  public static func writeByHand(_ byHand: Bool) {
    CFPreferencesSetAppValue(byHandKey, byHand ? kCFBooleanTrue : kCFBooleanFalse, oskDomain)
    CFPreferencesAppSynchronize(oskDomain)
    notify_post(byHandNotifyName)
  }

  public static func write(_ mode: PianoOskLayoutMode) {
    let raw = mode.rawString as CFString
    let isSplit: CFBoolean = (mode == .split) ? kCFBooleanTrue : kCFBooleanFalse
    CFPreferencesSetAppValue(layoutKey, raw, touchKeyboardDomain)
    CFPreferencesSetAppValue(splitKey, isSplit, touchKeyboardDomain)
    CFPreferencesAppSynchronize(touchKeyboardDomain)

    CFPreferencesSetAppValue(layoutKey, raw, oskDomain)
    CFPreferencesSetAppValue(splitKey, isSplit, oskDomain)
    CFPreferencesAppSynchronize(oskDomain)

    let stamp = modeState(mode, milliseconds: UInt64(Date().timeIntervalSince1970 * 1000))
    var token: Int32 = NOTIFY_TOKEN_INVALID
    if notify_register_check(notifyName, &token) == UInt32(NOTIFY_STATUS_OK), token != NOTIFY_TOKEN_INVALID {
      _ = notify_set_state(token, stamp)
      notify_cancel(token)
    }
    DistributedNotificationCenter.default().postNotificationName(
      Notification.Name(notifyName),
      object: nil,
      userInfo: notificationUserInfo(for: mode),
      deliverImmediately: true
    )
    notify_post(notifyName)
  }
}

// MARK: - The answer of "check for updates", on the button that asks for it

public enum PianoUpdateAnswer: Equatable, Sendable {
  case idle                // not checked since the app started
  case checking
  case upToDate(String)    // the installed version
  case available(String)   // the new one
  case failed              // neither GitHub nor a mirror answered

  public var buttonTitle: String {
    switch self {
    case .idle: return PianoL10n.s(en: "Check for Updates", zh: "一键检查更新")
    case .checking: return PianoL10n.s(en: "Checking…", zh: "正在检查…")
    case .upToDate(let version): return PianoL10n.s(en: "Up to Date: v\(version)", zh: "已是最新 v\(version)")
    case .available(let version): return PianoL10n.s(en: "Upgrade to v\(version)", zh: "升级到 v\(version)")
    case .failed: return PianoL10n.s(en: "No Answer · Try Again", zh: "没有回应 · 重试")
    }
  }

  /// What the capsule says when a check the user started has ended.
  public var spoken: (title: String, subtitle: String)? {
    switch self {
    case .checking: return nil
    case .idle: return (PianoL10n.s(en: "Cannot check for updates", zh: "无法检查更新"),
                        PianoL10n.s(en: "This build has no version number", zh: "这个构建没有版本号"))
    case .upToDate(let version): return (PianoL10n.s(en: "Up to date", zh: "已是最新"),
                                         PianoL10n.s(en: "v\(version) is the newest version", zh: "v\(version) 就是最新版本"))
    case .available(let version): return (PianoL10n.s(en: "New version v\(version)", zh: "有新版本 v\(version)"),
                                          PianoL10n.s(en: "Tap the button again to upgrade", zh: "再点一次按钮即可升级"))
    case .failed: return (PianoL10n.s(en: "The check did not finish", zh: "没有检查成功"),
                          PianoL10n.s(en: "The network or GitHub did not answer", zh: "网络不通，或 GitHub 没有回应"))
    }
  }

  public var symbolName: String {
    switch self {
    case .available: return "arrow.down.circle.fill"
    case .upToDate: return "checkmark.circle.fill"
    case .failed: return "exclamationmark.triangle.fill"
    case .idle, .checking: return "arrow.triangle.2.circlepath"
    }
  }
}

// MARK: - 3. Touch Lock Screen (piano-unlock Status & Launcher)

public struct PianoUnlockSnapshot: Equatable, Sendable {
  public var installed: Bool
  public var enabled: Bool
  public var pinEnabled: Bool
  public var patternEnabled: Bool
  public var defaultMode: String

  public init(
    installed: Bool = false,
    enabled: Bool = false,
    pinEnabled: Bool = false,
    patternEnabled: Bool = false,
    defaultMode: String = "pin"
  ) {
    self.installed = installed
    self.enabled = enabled
    self.pinEnabled = pinEnabled
    self.patternEnabled = patternEnabled
    self.defaultMode = defaultMode
  }

  public var isActive: Bool {
    enabled && (pinEnabled || patternEnabled)
  }

  public var subtitle: String {
    if isActive {
      if pinEnabled && patternEnabled {
        return PianoL10n.s(en: "PIN + Pattern On", zh: "PIN + 手势已启用")
      }
      if patternEnabled || defaultMode == "pattern" {
        return PianoL10n.s(en: "3×3 Pattern On", zh: "九宫格手势已启用")
      }
      return PianoL10n.s(en: "Numeric PIN On", zh: "数字 PIN 已启用")
    }
    if installed {
      return PianoL10n.s(en: "Set PIN / Pattern", zh: "点击设置 PIN / 手势")
    }
    return PianoL10n.s(en: "Lock Screen Prefs", zh: "点击打开锁屏设置")
  }

  public static func parseDictionary(_ dict: [String: Any], installedFallback: Bool = true) -> PianoUnlockSnapshot {
    func flag(_ keys: [String]) -> Bool? {
      for k in keys {
        if let b = dict[k] as? Bool { return b }
        if let n = dict[k] as? NSNumber { return n.intValue != 0 }
        if let s = (dict[k] as? String)?.lowercased() {
          if s == "on" || s == "true" || s == "1" || s == "enabled" { return true }
          if s == "off" || s == "false" || s == "0" || s == "disabled" { return false }
        }
      }
      return nil
    }
    let pin = flag(["pinEnabled", "PinEnabled", "hasPin", "pin_enrolled"]) ?? false
    let pat = flag(["patternEnabled", "PatternEnabled", "hasPattern", "pattern_enrolled"]) ?? false
    let en = flag(["authdbEnabled", "enabled", "Enabled", "UnlockEnabled"]) ?? (pin || pat)
    let defMode = (dict["defaultMode"] as? String ?? dict["DefaultMode"] as? String ?? (pat && !pin ? "pattern" : "pin")).lowercased()
    return PianoUnlockSnapshot(
      installed: installedFallback || en || pin || pat,
      enabled: en,
      pinEnabled: pin,
      patternEnabled: pat,
      defaultMode: defMode == "pattern" ? "pattern" : "pin"
    )
  }

  public static func parseJSON(_ data: Data) -> PianoUnlockSnapshot? {
    guard let obj = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any] else {
      return nil
    }
    return parseDictionary(obj, installedFallback: true)
  }
}

public enum PianoUnlockBridge {
  public static let notifyName = "com.unixnu.piano-unlock.changed"
  public static let primarySocketPath = "/var/run/piano-unlock.sock"
  public static let fallbackSocketPath = "/var/run/com.unixnu.piano-unlock.sock"
  public static let socketPaths = [
    primarySocketPath,
    fallbackSocketPath,
  ]
  public static let statusFiles = [
    "/private/var/db/piano-unlock/status.json",
    "/private/var/run/piano-unlock.json",
  ]
  public static let plistPaths = [
    "/Library/Preferences/com.unixnu.piano-unlock.plist",
    "/Library/Preferences/org.unixnu.piano-unlock.plist",
  ]
  public static let daemonCandidates = [
    "/usr/local/libexec/piano-unlockd",
    "/usr/local/libexec/piano-unlock",
    "/usr/local/bin/piano-unlock",
  ]

  public static func isInstalled(fileManager fm: FileManager = .default) -> Bool {
    for p in daemonCandidates + socketPaths {
      if Darwin.access(p, F_OK) == 0 || fm.fileExists(atPath: p) { return true }
    }
    return false
  }

  public static func querySocketStatus(path: String) -> PianoUnlockSnapshot? {
    let fd = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
    guard fd >= 0 else { return nil }
    defer { Darwin.close(fd) }

    var tv = timeval(tv_sec: 0, tv_usec: 60_000)
    _ = setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))
    _ = setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))

    var addr = sockaddr_un()
    addr.sun_family = sa_family_t(AF_UNIX)
    let utf8 = Array(path.utf8CString)
    let maxLen = MemoryLayout.size(ofValue: addr.sun_path)
    guard utf8.count <= maxLen else { return nil }
    withUnsafeMutableBytes(of: &addr.sun_path) { raw in
      for (i, c) in utf8.enumerated() {
        raw[i] = UInt8(bitPattern: c)
      }
    }
    let addrLen = socklen_t(MemoryLayout<sockaddr_un>.size)
    let connected = withUnsafePointer(to: &addr) { ptr in
      ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
        Darwin.connect(fd, sa, addrLen)
      }
    }
    guard connected == 0 else { return nil }

    let req = "{\"cmd\":\"status\"}\n"
    let sent = req.withCString { cstr in
      Darwin.send(fd, cstr, strlen(cstr), 0)
    }
    guard sent > 0 else { return nil }

    var buf = [UInt8](repeating: 0, count: 2048)
    let n = Darwin.recv(fd, &buf, buf.count - 1, 0)
    guard n > 0 else { return nil }
    let line = Data(buf[0..<n]).split(separator: 0x0A).first.map { Data($0) } ?? Data(buf[0..<n])
    return PianoUnlockSnapshot.parseJSON(line)
  }

  public static func probe(
    socketPaths: [String] = socketPaths,
    statusFiles: [String] = statusFiles,
    plistPaths: [String] = plistPaths,
    includeHomePlist: Bool = true
  ) -> PianoUnlockSnapshot {
    let fm = FileManager.default
    let installed = isInstalled(fileManager: fm)

    for sock in socketPaths {
      if let snap = querySocketStatus(path: sock) {
        return snap
      }
    }
    for jf in statusFiles where fm.isReadableFile(atPath: jf) {
      if let data = try? Data(contentsOf: URL(fileURLWithPath: jf)),
         let snap = PianoUnlockSnapshot.parseJSON(data) {
        return snap
      }
    }
    var candidatePlists = plistPaths
    if includeHomePlist {
      candidatePlists.append(
        (fm.homeDirectoryForCurrentUser.path as NSString)
          .appendingPathComponent("Library/Preferences/com.unixnu.piano-unlock.plist")
      )
    }
    for pl in candidatePlists where fm.isReadableFile(atPath: pl) {
      if let data = try? Data(contentsOf: URL(fileURLWithPath: pl)),
         let obj = (try? PropertyListSerialization.propertyList(from: data, format: nil)) as? [String: Any] {
        return PianoUnlockSnapshot.parseDictionary(obj, installedFallback: installed)
      }
    }
    return PianoUnlockSnapshot(installed: installed)
  }
}

// MARK: - 4. ProMotion Refresh Rate Presets (60 / 90 / 120 / 144 Hz + piano-panel-rate sync)

public enum PianoRefreshPreset: Int, CaseIterable, Identifiable, Sendable {
  case power60 = 60
  case smooth90 = 90
  case balanced120 = 120
  case max144 = 144

  public var id: Int { rawValue }

  public var shortTitle: String {
    switch self {
    case .power60: return PianoL10n.s(en: "Saver 60Hz", zh: "省电 60Hz")
    case .smooth90: return PianoL10n.s(en: "Light 90Hz", zh: "轻快 90Hz")
    case .balanced120: return PianoL10n.s(en: "Adaptive 120Hz", zh: "均衡 120Hz")
    case .max144: return PianoL10n.s(en: "Max 144Hz", zh: "满血 144Hz")
    }
  }

  public var fullTitle: String {
    switch self {
    case .power60: return PianoL10n.s(en: "Power Saver 60Hz", zh: "省电 60Hz")
    case .smooth90: return PianoL10n.s(en: "Light 90Hz", zh: "轻快 90Hz")
    case .balanced120: return PianoL10n.s(en: "Balanced Adaptive 120Hz", zh: "均衡自适应 120Hz")
    case .max144: return PianoL10n.s(en: "Full Speed 144Hz", zh: "满血 144Hz")
    }
  }

  public var subtitle: String {
    switch self {
    case .power60: return PianoL10n.s(en: "Extended battery endurance", zh: "静态阅读与超长续航")
    case .smooth90: return PianoL10n.s(en: "Smoother scrolling, modest power", zh: "滚动更顺，耗电不多")
    case .balanced120: return PianoL10n.s(en: "Smooth daily ProMotion", zh: "日常丝滑与功耗均衡")
    case .max144: return PianoL10n.s(en: "3.2K 144Hz peak responsiveness", zh: "3.2K 满帧极致跟手")
    }
  }

  public var symbolName: String {
    switch self {
    case .power60: return "leaf.fill"
    case .smooth90: return "wind"
    case .balanced120: return "sparkles"
    case .max144: return "bolt.horizontal.fill"
    }
  }
}

public struct PianoDisplayModeCandidate: Equatable, Sendable {
  public let width: Int
  public let height: Int
  public let pixelWidth: Int
  public let pixelHeight: Int
  public let refreshRate: Double

  public init(width: Int, height: Int, pixelWidth: Int, pixelHeight: Int, refreshRate: Double) {
    self.width = width
    self.height = height
    self.pixelWidth = pixelWidth
    self.pixelHeight = pixelHeight
    self.refreshRate = refreshRate
  }
}

/// Why the panel runs at less than the rate chosen: the desktop's size, which the display core cannot scale that often,
/// the pen, or Low Power Mode.
public enum PianoRateReason: Equatable, Sendable {
  case size, pen, saver
}

public struct PianoLoweredRate: Equatable, Sendable {
  public let chosen: PianoRefreshPreset
  public let reason: PianoRateReason
}

public enum PianoProMotionCore {
  public static func nearestPreset(forRefreshHz hz: Double) -> PianoRefreshPreset {
    if hz <= 0 { return .balanced120 }
    if hz < 75.0 { return .power60 }
    if hz < 105.0 { return .smooth90 }
    if hz < 132.0 { return .balanced120 }
    return .max144
  }

  /// The rate chosen and what keeps the panel below it, as piano-panel-rate decides it. mostRows: what the driver scales at the rate
  /// chosen (nil: it does not say). Low Power Mode's 60 Hz is under the other two; then the size: with the pen put away it would still hold.
  public static func lowered(measuredHz: Double, chosenHz: Int?, rows: Int, mostRows: Double?, penInUse: Bool, saver: Bool) -> PianoLoweredRate? {
    let measured = nearestPreset(forRefreshHz: measuredHz)
    guard let chosen = chosenHz.flatMap(PianoRefreshPreset.init), chosen.rawValue > measured.rawValue else { return nil }
    if saver && measured == .power60 { return PianoLoweredRate(chosen: chosen, reason: .saver) }
    if let mostRows, Double(rows) > mostRows { return PianoLoweredRate(chosen: chosen, reason: .size) }
    return penInUse && chosen == .max144 && measured == .balanced120 ? PianoLoweredRate(chosen: chosen, reason: .pen) : nil
  }

  /// The rates a button may stand for: those macOS has at the current size.
  public static func presets(
    candidates: [PianoDisplayModeCandidate],
    currentWidth: Int, currentHeight: Int, currentPixelWidth: Int, currentPixelHeight: Int
  ) -> [PianoRefreshPreset] {
    PianoRefreshPreset.allCases.filter {
      selectModeIndex(candidates: candidates, currentWidth: currentWidth, currentHeight: currentHeight,
                      currentPixelWidth: currentPixelWidth, currentPixelHeight: currentPixelHeight, targetHz: $0.rawValue) != nil
    }
  }

  public static func selectModeIndex(
    candidates: [PianoDisplayModeCandidate],
    currentWidth: Int,
    currentHeight: Int,
    currentPixelWidth: Int,
    currentPixelHeight: Int,
    targetHz: Int
  ) -> Int? {
    let target = Double(targetHz)
    // Pass 1: exact logical + exact HiDPI pixel backing match (same rule as piano-panel-rate.c).
    if let exact = candidates.firstIndex(where: {
      $0.width == currentWidth &&
      $0.height == currentHeight &&
      $0.pixelWidth == currentPixelWidth &&
      $0.pixelHeight == currentPixelHeight &&
      abs($0.refreshRate - target) < 1.0
    }) {
      return exact
    }
    // Pass 2: logical resolution match preferring highest pixelWidth (HiDPI).
    var bestIdx: Int? = nil
    var bestPixels = -1
    for (i, c) in candidates.enumerated() {
      guard c.width == currentWidth, c.height == currentHeight, abs(c.refreshRate - target) < 1.0 else {
        continue
      }
      if c.pixelWidth > bestPixels {
        bestPixels = c.pixelWidth
        bestIdx = i
      }
    }
    return bestIdx
  }
}

public enum PianoProMotionBridge {
  public static let notifyName = "com.unixnu.piano-panel-rate.changed"

  public static func resolveBuiltinDisplayID() -> CGDirectDisplayID {
    var ids = [CGDirectDisplayID](repeating: kCGNullDirectDisplay, count: 16)
    var count: UInt32 = 0
    guard CGGetOnlineDisplayList(16, &ids, &count) == .success, count > 0 else {
      return CGMainDisplayID()
    }
    for i in 0..<Int(count) where CGDisplayIsBuiltin(ids[i]) != 0 {
      return ids[i]
    }
    return CGMainDisplayID()
  }

  /// A number the display drivers publish; the class can have an instance for an external output without it.
  private static func driverNumber(_ className: String, _ key: String) -> Double? {
    var it: io_iterator_t = 0
    guard IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching(className), &it) == KERN_SUCCESS else { return nil }
    defer { IOObjectRelease(it) }
    var found: Double?
    while case let service = IOIteratorNext(it), service != 0 {
      if let n = IORegistryEntryCreateCFProperty(service, key as CFString, kCFAllocatorDefault, 0)?.takeRetainedValue() as? NSNumber {
        found = n.doubleValue
      }
      IOObjectRelease(service)
    }
    return found
  }

  /// True when the panel could not take this rate and kept the one it had.
  public static func panelRefused(_ preset: PianoRefreshPreset) -> Bool {
    driverNumber("NativeGopDisplay", "PianoRefreshRefused") == Double(preset.rawValue)
  }

  private static func modesOfPanel() -> (panel: CGDirectDisplayID, current: CGDisplayMode, modes: [CGDisplayMode],
                                         candidates: [PianoDisplayModeCandidate])? {
    let panel = resolveBuiltinDisplayID()
    let opts = [kCGDisplayShowDuplicateLowResolutionModes: kCFBooleanTrue as Any] as CFDictionary
    guard let cur = CGDisplayCopyDisplayMode(panel),
          let modes = CGDisplayCopyAllDisplayModes(panel, opts) as? [CGDisplayMode], !modes.isEmpty else { return nil }
    let candidates = modes.map {
      PianoDisplayModeCandidate(width: $0.width, height: $0.height, pixelWidth: $0.pixelWidth, pixelHeight: $0.pixelHeight,
                                refreshRate: $0.refreshRate)
    }
    return (panel, cur, modes, candidates)
  }

  /// The rates of the built-in panel at its current size.
  public static func availablePresets() -> [PianoRefreshPreset] {
    guard let p = modesOfPanel() else { return [] }
    return PianoProMotionCore.presets(candidates: p.candidates, currentWidth: p.current.width, currentHeight: p.current.height,
                                      currentPixelWidth: p.current.pixelWidth, currentPixelHeight: p.current.pixelHeight)
  }

  /// The rate the driver counted on the panel's frames after its last change; macOS's own number only where there is none.
  public static func readCurrentRefreshHz(fallbackLiveHz: Double = 0) -> Double {
    if let mhz = driverNumber("PianoDpu", "piano-dpu-refresh-mhz"), mhz >= 30_000 { return mhz * 0.001 }
    let panel = resolveBuiltinDisplayID()
    if let mode = CGDisplayCopyDisplayMode(panel), mode.refreshRate >= 30.0 {
      return mode.refreshRate
    }
    if fallbackLiveHz >= 30.0 {
      return fallbackLiveHz
    }
    return 120.0
  }

  private static let rateAgent = "com.unixnu.piano-panel-rate" as CFString, chosenRate = "PreferredRefreshRate" as CFString

  /// The user's rate while piano-panel-rate has the panel at a lower one, and why; else nil.
  public static func lowered(measuredHz: Double) -> PianoLoweredRate? {
    CFPreferencesAppSynchronize(rateAgent)
    let chosen = CFPreferencesCopyAppValue(chosenRate, rateAgent) as? Int
    let mode = CGDisplayCopyDisplayMode(resolveBuiltinDisplayID())
    return PianoProMotionCore.lowered(
      measuredHz: measuredHz, chosenHz: chosen,
      rows: mode.map { min($0.pixelWidth, $0.pixelHeight) } ?? 0,   // a turned display swaps them
      mostRows: chosen.flatMap { driverNumber("PianoDpu", "piano-dpu-scale-rows-\($0)") },
      penInUse: driverNumber("PianoTouch", "PianoPenInUse") == 1, saver: ProcessInfo.processInfo.isLowPowerModeEnabled)
  }

  /// Asks macOS for the rate at the current size. macOS keeps the choice and piano-panel-rate notes it for displays not met before, as
  /// it does with one from System Settings. What the panel made of it: panelRefused().
  @discardableResult
  public static func applyPreset(_ preset: PianoRefreshPreset) -> Bool {
    guard let (panel, cur, modes, candidates) = modesOfPanel() else {
      return false
    }
    let lowered = lowered(measuredHz: cur.refreshRate) != nil
    if !lowered, abs(cur.refreshRate - Double(preset.rawValue)) < 1.0 { return true }
    guard let idx = PianoProMotionCore.selectModeIndex(
      candidates: candidates,
      currentWidth: cur.width,
      currentHeight: cur.height,
      currentPixelWidth: cur.pixelWidth,
      currentPixelHeight: cur.pixelHeight,
      targetHz: preset.rawValue
    ) else {
      return false
    }

    var cfg: CGDisplayConfigRef?
    guard CGBeginDisplayConfiguration(&cfg) == .success, let cfg else {
      return false
    }
    guard CGConfigureDisplayWithDisplayMode(cfg, panel, modes[idx], nil) == .success else {
      CGCancelDisplayConfiguration(cfg)
      return false
    }
    guard CGCompleteDisplayConfiguration(cfg, .permanently) == .success else { return false }
    if lowered {   // 120 Hz is what the agent sees already: it would not know that it is a choice now
      CFPreferencesSetAppValue(chosenRate, preset.rawValue as CFNumber, rateAgent)
      CFPreferencesAppSynchronize(rateAgent)
    }
    notify_post(notifyName)
    return true
  }
}

// MARK: - 5. Smoothness First: macOS's own Reduce Transparency, which spares WindowServer the blur and glass passes on the GPU

public enum PianoReduceTransparencyBridge {
  public static let library =
    "/System/Library/PrivateFrameworks/UniversalAccess.framework/Frameworks/UniversalAccessCore.framework/UniversalAccessCore"
  public static let setterName = "UAReduceTransparencySetEnabled"
  public static let settingsURL = "x-apple.systempreferences:com.apple.Accessibility-Settings.extension?Seeing_Display"
  private typealias Setter = @convention(c) (Bool) -> Void

  // The setter System Settings uses: it writes com.apple.universalaccess reduceTransparency and posts the change to every process,
  // WindowServer among them. The bare preference write is refused without Full Disk Access and tells nobody.
  private static let setter: Setter? = {
    guard let handle = dlopen(library, RTLD_LAZY | RTLD_LOCAL), let symbol = dlsym(handle, setterName) else { return nil }
    return unsafeBitCast(symbol, to: Setter.self)
  }()

  public static var isAvailable: Bool { setter != nil }

  public static func read() -> Bool { NSWorkspace.shared.accessibilityDisplayShouldReduceTransparency }

  // False when this macOS lacks the setter: the caller opens System Settings instead of showing a choice nobody took.
  public static func write(_ enabled: Bool) -> Bool {
    guard let setter else { return false }
    setter(enabled)
    return true
  }

  @MainActor
  public static func openSettings() {
    if let url = URL(string: settingsURL) { NSWorkspace.shared.open(url) }
  }
}

// MARK: - 6. Auto-Rotate Bridge (com.unixnu.piano-rotated)

public enum PianoAutoRotateBridge {
  public static let domain: CFString = "com.unixnu.piano-rotated" as CFString
  public static let lockedKey: CFString = "Locked" as CFString
  public static let notifyName = "com.unixnu.piano-rotated.prefs"

  public static func readEnabled() -> Bool {
    CFPreferencesAppSynchronize(domain)
    var valid: DarwinBoolean = false
    let locked = CFPreferencesGetAppBooleanValue(lockedKey, domain, &valid)
    if !valid.boolValue {
      return true // piano-rotated starts unlocked (auto-rotate ON) by default
    }
    return !locked
  }

  public static func setEnabled(_ enabled: Bool) {
    let locked: CFBoolean = enabled ? kCFBooleanFalse : kCFBooleanTrue
    CFPreferencesSetAppValue(lockedKey, locked, domain)
    CFPreferencesAppSynchronize(domain)
    notify_post(notifyName)
  }
}
