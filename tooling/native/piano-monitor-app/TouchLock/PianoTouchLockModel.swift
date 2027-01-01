// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// 触控锁屏: what the page knows and does. piano-unlockd keeps the vault and changes the login rule; this asks it.
import Foundation
import Observation

/// Bytes the user typed. They live in this one buffer, which is wiped when they are used, replaced or dropped.
final class PianoSecret: @unchecked Sendable {   // a request reads it while the model, which alone changes it, waits
  static let capacity = 1024
  private let bytes = UnsafeMutablePointer<CChar>.allocate(capacity: capacity)
  private(set) var count = 0

  init() { bytes.initialize(repeating: 0, count: Self.capacity) }
  deinit { wipe(); bytes.deallocate() }

  var isEmpty: Bool { count == 0 }
  func wipe() { PianoTouchLockWipe(bytes, Self.capacity); count = 0 }

  func append(_ byte: UInt8) {
    guard count < Self.capacity - 1 else { return }
    bytes[count] = CChar(bitPattern: byte)
    count += 1
  }
  func removeLast() {
    guard count > 0 else { return }
    count -= 1
    bytes[count] = 0
  }
  func set(_ utf8: some Sequence<UInt8>) { wipe(); utf8.forEach(append) }
  func take(_ other: PianoSecret) {
    wipe()
    bytes.update(from: other.bytes, count: Self.capacity)
    count = other.count
    other.wipe()
  }
  func matches(_ other: PianoSecret) -> Bool { count == other.count && memcmp(bytes, other.bytes, count) == 0 }
  func withCString<T>(_ body: (UnsafePointer<CChar>) -> T) -> T { body(bytes) }
}

struct PianoTouchLockStatus: Equatable, Sendable {
  var on = false              // the login rule shows the PIN and pattern screen
  var pin = false
  var pattern = false
  var defaultMode = "pin"
  var autoLogin = false
  var wait = 0                // seconds until the next try
  var passwordOnly = false    // too many wrong tries: the lock screen takes the Mac password alone
  var damaged = false
  var publicPassword = false  // after a setup only: the account still has the password the installer shows

  init() {}
  init?(_ reply: [String: Any]) {
    guard let on = reply["authdbEnabled"] as? Bool else { return nil }
    self.on = on
    pin = reply["pinEnabled"] as? Bool ?? false
    pattern = reply["patternEnabled"] as? Bool ?? false
    defaultMode = reply["defaultMode"] as? String ?? "pin"
    autoLogin = reply["autoLoginEnabled"] as? Bool ?? false
    wait = reply["cooldownRemaining"] as? Int ?? 0
    passwordOnly = reply["forceNativePassword"] as? Bool ?? false
    damaged = reply["vaultCorrupt"] as? Bool ?? false
    publicPassword = reply["publicPassword"] as? Bool ?? false
  }
}

/// How a request ended. The service's codes are piano-unlockd.mm's errJson.
enum PianoTouchLockReply: Equatable, Sendable {
  case status(PianoTouchLockStatus)
  case refused(code: String, detail: String)
  case noService, noReply

  init(_ answer: PianoTouchLockAnswer, _ text: String?) {
    switch answer {
    case .noService: self = .noService
    case .answered:
      let object = text.flatMap { try? JSONSerialization.jsonObject(with: Data($0.utf8)) } as? [String: Any] ?? [:]
      if let status = PianoTouchLockStatus(object) { self = .status(status) }
      else if let code = object["error"] as? String { self = .refused(code: code, detail: object["detail"] as? String ?? "") }
      else { self = .noReply }
    default: self = .noReply
    }
  }

  /// What went wrong and what to do, for the user.
  var problem: String? {
    switch self {
    case .status: return nil
    case .noService:
      return PianoL10n.s(en: "The unlock service (piano-unlockd) is not running. Restart the tablet; if it stays like this, install the system again under Install & Update.",
                         zh: "解锁服务（piano-unlockd）没有运行。请重启平板再试；如果仍然这样，请在「安装与更新」里重新安装一次。")
    case .noReply:
      return PianoL10n.s(en: "The unlock service did not answer in time. Look at the state above before you try again: the change may have been made.",
                         zh: "解锁服务没有及时回应。改动可能已经生效，请先看上面的状态再重试。")
    case .refused(let code, let detail):
      switch code {
      case "invalid_macos_password":
        return PianoL10n.s(en: "That is not this Mac account's password. Nothing was changed.", zh: "Mac 登录密码不对，没有做任何改动。")
      case "unauthorized":
        return PianoL10n.s(en: "The unlock service only takes this from the user who is logged in at the screen.", zh: "解锁服务只接受当前正在使用屏幕的用户。")
      case "invalid_pin_format": return PianoL10n.s(en: "A PIN has 4 to 8 digits.", zh: "PIN 需要 4 到 8 位数字。")
      case "invalid_pattern_format": return PianoL10n.s(en: "A pattern joins at least 4 dots.", zh: "手势至少要连接 4 个点。")
      case "vault_missing": return PianoL10n.s(en: "Set a PIN or a pattern first.", zh: "请先设置 PIN 或手势。")
      case "enable_authdb_failed":
        return PianoL10n.s(en: "The PIN or pattern is stored, but the lock screen could not be switched over: ", zh: "PIN 或手势已保存，但锁屏没有切换成功：") + detail
      case "disable_authdb_failed":
        return PianoL10n.s(en: "The touch lock could not be switched off: ", zh: "触控锁屏没有关闭成功：") + detail
      default:
        return PianoL10n.s(en: "The unlock service refused: ", zh: "解锁服务拒绝了请求：") + ([code, detail].filter { !$0.isEmpty }.joined(separator: " · "))
      }
    }
  }
}

struct PianoTouchLockRequest: Sendable {
  var command: String
  var password: PianoSecret?
  var secret: PianoSecret?
  var options: String?
}

@MainActor @Observable
final class PianoTouchLockModel {
  enum Method: String, Equatable { case pin, pattern }
  enum Job: Equatable { case set(Method), clearTries, switchOff(autoLogin: Bool), switchOn }
  enum Step: Equatable { case home, enter(Method), again(Method), password(Job), working, done(String) }
  static let pinDigits = 4...8
  /// This app's note that switching the touch lock on ended the automatic login, so that switching it off can offer it again.
  static let endedAutoLogin = "TouchLockEndedAutoLogin"

  private(set) var step = Step.home
  private(set) var status: PianoTouchLockStatus?   // nil: not known yet, or no service
  private(set) var problem: String?
  private(set) var digits = 0
  private(set) var shakes = 0
  private(set) var prefersNative = false

  @ObservationIgnored private let entry = PianoSecret()
  @ObservationIgnored private let first = PianoSecret()
  @ObservationIgnored private let password = PianoSecret()
  @ObservationIgnored private let send: @Sendable (PianoTouchLockRequest) async -> PianoTouchLockReply
  @ObservationIgnored private let native: (read: () -> Bool, write: (Bool) -> Bool)
  @ObservationIgnored private let defaults: UserDefaults
  /// The welcome guide's: a new PIN or pattern is sent without a password first. The service takes it while the tablet still logs in by
  /// itself and nothing was ever set (piano-unlockd.mm, takeAutoLoginPassword); otherwise the password is asked as in the settings.
  @ObservationIgnored private let firstStart: Bool
  @ObservationIgnored private var run = 0   // which request's answer counts
  @ObservationIgnored var onChange: () -> Void = {}

  init(send: @escaping @Sendable (PianoTouchLockRequest) async -> PianoTouchLockReply = { await PianoTouchLockModel.ask($0) },
       native: (read: () -> Bool, write: (Bool) -> Bool) = (PianoTouchLockPrefersNative, PianoTouchLockSetPrefersNative),
       defaults: UserDefaults = .standard, firstStart: Bool = false) {
    self.firstStart = firstStart
    self.send = send
    self.native = native
    self.defaults = defaults
  }

  /// A setup derives a key, probes the login plug-in and runs /usr/bin/security several times: it gets a minute.
  nonisolated static func ask(_ request: PianoTouchLockRequest) async -> PianoTouchLockReply {
    await withCheckedContinuation { done in
      DispatchQueue.global(qos: .userInitiated).async {
        var text: NSString?
        func secret<T>(_ value: PianoSecret?, _ body: (UnsafePointer<CChar>?) -> T) -> T { value.map { $0.withCString { body($0) } } ?? body(nil) }
        let answer = secret(request.password) { password in
          secret(request.secret) { PianoTouchLockAsk(request.command, password, $0, request.options, request.command == "status" ? 5 : 60, &text) }
        }
        done.resume(returning: PianoTouchLockReply(answer, text as String?))
      }
    }
  }

  var isOn: Bool { status.map { $0.on && ($0.pin || $0.pattern) } ?? false }
  var hasSecret: Bool { status.map { $0.pin || $0.pattern } ?? false }
  var canRestoreAutoLogin: Bool { defaults.bool(forKey: Self.endedAutoLogin) }
  var pinReady: Bool { Self.pinDigits.contains(digits) }
  /// How many digits the keypad may still enter.
  var pinRoom: Int { (step == .again(.pin) ? first.count : Self.pinDigits.upperBound) - digits }

  // MARK: The start page

  /// Read the state, and go straight to a method's setup when the user came for it.
  func open(_ method: Method? = nil) async {
    cancel()
    await refresh()
    if let method, status != nil { start(method) }
  }

  /// The guide's page: the board at once, unless a PIN or a pattern is set or the service does not answer.
  func openGuide() async {
    guard step != .working else { return }
    await open()
    if step == .home, status != nil, !hasSecret { start(.pattern) }
  }
  /// The guide went to another page or closed. What the service is doing is left to end.
  func leaveGuide() { if step != .working { cancel() } }

  func refresh() async {
    prefersNative = native.read()
    let reply = await send(PianoTouchLockRequest(command: "status"))
    if case .status(let next) = reply { status = next } else { status = nil }
    if step == .home { problem = reply.problem }
  }

  func setPrefersNative(_ on: Bool) {
    if !native.write(on) { problem = PianoL10n.s(en: "The setting could not be stored.", zh: "设置没有保存成功。") }
    prefersNative = native.read()
  }

  func setDefault(_ method: Method) async {
    let reply = await send(PianoTouchLockRequest(command: "set_prefs", options: "\"defaultMode\":\"\(method.rawValue)\""))
    if case .status(let next) = reply { status = next }
    problem = reply.problem
  }

  // MARK: A new PIN or pattern, entered twice

  func start(_ method: Method) {
    wipe()
    problem = nil
    step = .enter(method)
  }

  func type(_ digit: UInt8) {
    guard step == .enter(.pin) || step == .again(.pin), (UInt8(ascii: "0")...UInt8(ascii: "9")).contains(digit),
          digits < Self.pinDigits.upperBound else { return }
    entry.append(digit)
    digits = entry.count
    if step == .again(.pin), digits == first.count { next() }
  }

  /// A line over the digits that ended before the PIN did: the repeat starts over, or its digits would lead the next line. The first
  /// entry has no length to miss.
  func unfinishedLine() {
    guard step == .again(.pin) else { return }
    fail(PianoL10n.s(en: "The line crossed only \(digits) digits. Draw it again.", zh: "只划到 \(digits) 位，请重新一笔划完。"))
    entry.wipe()
    digits = 0
  }

  func deleteDigit() { entry.removeLast(); digits = entry.count }

  func draw(_ dots: [Int]) {
    guard step == .enter(.pattern) || step == .again(.pattern) else { return }
    guard dots.count >= 4 else { fail(PianoL10n.s(en: "Join at least 4 dots.", zh: "至少要连接 4 个点。")); return }
    entry.wipe()
    for (i, dot) in dots.enumerated() {
      if i > 0 { entry.append(UInt8(ascii: "-")) }
      entry.append(UInt8(ascii: "0") + UInt8(dot))
    }
    next()
  }

  func next() {
    switch step {
    case .enter(let method):
      if method == .pin, !pinReady { return }
      first.take(entry)
      digits = 0
      problem = nil
      step = .again(method)
    case .again(let method):
      guard entry.matches(first) else {
        start(method)
        fail(PianoL10n.s(en: "The two entries differ. Start again.", zh: "两次输入不一样，请重新设置。"))
        return
      }
      entry.wipe()
      digits = 0
      problem = nil
      if firstStart {
        step = .working
        Task { await perform(.set(method)) }
      } else {
        step = .password(.set(method))
      }
    default: break
    }
  }

  // MARK: What the service does

  func clearTries() { problem = nil; step = .password(.clearTries) }

  func switchOn() async { await perform(.switchOn) }

  /// This app may switch the touch lock off without a password; to bring the automatic login back the service wants one.
  func switchOff(restoringAutoLogin: Bool) async {
    problem = nil
    if restoringAutoLogin { step = .password(.switchOff(autoLogin: true)) } else { await perform(.switchOff(autoLogin: false)) }
  }

  /// The password field's text. The PIN or pattern stays for another try when the password was wrong.
  @discardableResult
  func submit(password text: some Sequence<UInt8>) -> Task<Void, Never>? {
    guard case .password(let job) = step else { return nil }
    password.set(text)
    guard !password.isEmpty else { return nil }
    return Task { await perform(job) }
  }

  private func perform(_ job: Job) async {
    // The request has its own buffers: they are wiped with it, whatever the window does meanwhile.
    let request: PianoTouchLockRequest
    let typed = PianoSecret(), secret = PianoSecret()
    let asked = !password.isEmpty
    typed.take(password)
    secret.take(first)
    switch job {
    case .set(let method): request = .init(command: "setup_\(method.rawValue)", password: asked ? typed : nil, secret: secret)
    case .clearTries: request = .init(command: "reset_lockout", password: asked ? typed : nil)
    case .switchOn: request = .init(command: "enable_authdb", password: asked ? typed : nil)
    case .switchOff(let autoLogin):
      request = .init(command: "disable_authdb", password: asked ? typed : nil, options: "\"reenableAutoLogin\":\(autoLogin)")
    }
    let hadAutoLogin = status?.autoLogin ?? false
    step = .working
    problem = nil
    run += 1
    let mine = run
    let reply = await send(request)
    guard mine == run else { return }   // the window was closed meanwhile
    if case .refused(code: "invalid_macos_password", _) = reply {
      first.take(secret)   // the PIN or pattern need not be entered again
      step = .password(job)
      if asked { fail(reply.problem) }
      return
    }
    guard case .status(let now) = reply else {
      step = .home
      await refresh()
      problem = reply.problem
      onChange()
      return
    }
    status = now
    if hadAutoLogin, !now.autoLogin { defaults.set(true, forKey: Self.endedAutoLogin) }
    if now.autoLogin { defaults.removeObject(forKey: Self.endedAutoLogin) }
    step = .done(sentence(job, now, endedAutoLogin: hadAutoLogin && !now.autoLogin))
    onChange()
  }

  private func sentence(_ job: Job, _ now: PianoTouchLockStatus, endedAutoLogin: Bool) -> String {
    var parts: [String]
    switch job {
    case .set(.pin): parts = [PianoL10n.s(en: "The PIN is set. The Mac password keeps working.", zh: "PIN 已设置。Mac 密码仍然可以使用。")]
    case .set(.pattern): parts = [PianoL10n.s(en: "The pattern is set. The Mac password keeps working.", zh: "手势已设置。Mac 密码仍然可以使用。")]
    case .switchOn: parts = [PianoL10n.s(en: "The touch lock is on.", zh: "触控锁屏已开启。")]
    case .clearTries: return PianoL10n.s(en: "The lock-out is over: the PIN and pattern work again.", zh: "锁定已解除，可以重新使用 PIN 和手势。")
    case .switchOff(let autoLogin):
      parts = [PianoL10n.s(en: "The touch lock is off. The lock screen takes the Mac password again.", zh: "触控锁屏已关闭，锁屏改回使用 Mac 密码。")]
      if autoLogin {
        parts.append(now.autoLogin
          ? PianoL10n.s(en: "The Mac logs in automatically again.", zh: "自动登录已恢复。")
          : PianoL10n.s(en: "The automatic login did not come back: set it in System Settings › Users & Groups.",
                        zh: "自动登录没有恢复，请在「系统设置 › 用户与群组」里重新打开。"))
      }
    }
    if endedAutoLogin { parts.append(PianoL10n.s(en: "The automatic login is now off.", zh: "自动登录已随之关闭。")) }
    if job != .switchOff(autoLogin: true), job != .switchOff(autoLogin: false), prefersNative {
      parts.append(PianoL10n.s(en: "The lock screen is still set to macOS's own, so this shows at login only.", zh: "「锁屏界面」现在选的是 macOS 锁屏，所以它只在开机登录时出现。"))
    }
    return parts.joined(separator: "\n")
  }

  private func fail(_ text: String?) { problem = text; shakes += 1 }

  /// Back to the start page, or the window closed. Whatever was typed is gone.
  func cancel() {
    run += 1
    wipe()
    problem = nil
    step = .home
  }

  private func wipe() {
    for secret in [entry, first, password] { secret.wipe() }
    digits = 0
  }
}
