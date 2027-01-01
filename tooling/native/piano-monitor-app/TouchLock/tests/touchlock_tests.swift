// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The touch lock window's model and its real socket client against a piano-unlockd that lives in this process: the service's own
// checks (password, formats, what a setup does to the login rule and the automatic login) are played, the user's are real.
import AppKit
import Foundation
import SwiftUI

private final class Service: @unchecked Sendable {
  let password = "p\"a\\ss 密码\u{1}"
  let lock = NSLock()
  var requests: [[String: Any]] = []
  var on = false, pin: String?, pattern: String?, mode = "pin", autoLogin = true, lockedOut = false, trusted = true
  var pluginLoads = true, silent = false, wait = 0.0, autoLoginComesBack = true, vouches = false
  private var fd: Int32 = -1

  func start(_ path: String) {
    unlink(path)
    let fd = socket(AF_UNIX, SOCK_STREAM, 0)
    var addr = sockaddr_un()
    addr.sun_family = sa_family_t(AF_UNIX)
    precondition(path.utf8.count < 104)
    withUnsafeMutableBytes(of: &addr.sun_path) { $0.copyBytes(from: path.utf8) }
    let bound = withUnsafePointer(to: &addr) { $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { bind(fd, $0, socklen_t(MemoryLayout<sockaddr_un>.size)) } }
    precondition(bound == 0 && listen(fd, 8) == 0)
    self.fd = fd
    Thread.detachNewThread { [self] in
      while true {
        let client = accept(fd, nil, nil)
        guard client >= 0 else { return }
        serve(client)
        close(client)
      }
    }
  }
  func stop() { shutdown(fd, SHUT_RDWR); close(fd) }

  private func serve(_ client: Int32) {
    var data = Data(), buffer = [UInt8](repeating: 0, count: 4096)
    while !data.contains(0x0A) {
      let n = read(client, &buffer, buffer.count)
      guard n > 0 else { return }
      data.append(contentsOf: buffer[0..<n])
    }
    let request = try! JSONSerialization.jsonObject(with: data) as! [String: Any]   // a line that is not JSON fails the test
    if request["cmd"] as? String != "status" { lock.withLock { requests.append(request) } }
    if silent { Thread.sleep(forTimeInterval: 2); return }
    if wait > 0 { Thread.sleep(forTimeInterval: wait) }
    let text = answer(request) + "\n"
    _ = text.withCString { write(client, $0, strlen($0)) }
  }

  private func answer(_ r: [String: Any]) -> String {
    let known = r["password"] as? String
    let ok = known == password && r["username"] as? String == NSUserName()
    func no(_ code: String, _ detail: String = "") -> String { "{\"ok\":false,\"error\":\"\(code)\"\(detail.isEmpty ? "" : ",\"detail\":\"\(detail)\"")}" }
    switch r["cmd"] as! String {
    case "status": break
    case "setup_pin", "setup_pattern":
      // The automatic login's user sets the first one without a password (piano-unlock/tests/service_host_test.mm)
      guard ok || (vouches && known == nil && autoLogin && pin == nil && pattern == nil) else { return no("invalid_macos_password") }
      let secret = r["secret"] as! String
      if r["cmd"] as! String == "setup_pin" {
        guard secret.wholeMatch(of: /[0-9]{4,8}/) != nil else { return no("invalid_pin_format") }
        pin = secret
      } else {
        guard secret.wholeMatch(of: /[0-8](-[0-8]){3,8}/) != nil else { return no("invalid_pattern_format") }
        pattern = secret
      }
      lockedOut = false
      guard pluginLoads else { return no("enable_authdb_failed", "PianoUnlock.bundle does not load") }
      on = true
      autoLogin = false
    case "enable_authdb":
      guard ok || (trusted && known == nil) else { return no("invalid_macos_password") }
      on = true
      autoLogin = false
    case "disable_authdb":
      let auto = r["reenableAutoLogin"] as! Bool
      guard ok || (trusted && known == nil && !auto) else { return no("invalid_macos_password") }
      on = false
      if auto { autoLogin = autoLoginComesBack }
    case "set_prefs": mode = r["defaultMode"] as! String
    case "reset_lockout":
      guard ok else { return no("invalid_macos_password") }
      lockedOut = false
    default: return no("unknown_cmd")
    }
    return "{\"ok\":true,\"authdbEnabled\":\(on),\"autoLoginEnabled\":\(autoLogin),\"vaultCorrupt\":false,\"pinEnabled\":\(pin != nil),"
      + "\"patternEnabled\":\(pattern != nil),\"defaultMode\":\"\(mode)\",\"cooldownRemaining\":0,\"forceNativePassword\":\(lockedOut)}"
  }
}

@main
struct TouchLockTests {
  @MainActor static func main() async {
    let path = CommandLine.arguments[1] + "/piano-unlock.sock"
    let suite = "w440-touchlock-\(getpid())"
    let defaults = UserDefaults(suiteName: suite)!
    defer { defaults.removePersistentDomain(forName: suite) }
    PianoL10n.overrideIsChinese = true
    var native = false, changes = 0
    let model = PianoTouchLockModel(native: ({ native }, { native = $0; return true }), defaults: defaults)
    model.onChange = { changes += 1 }
    func pin(_ digits: String) { digits.utf8.forEach(model.type) }

    await model.open()
    precondition(model.status == nil && model.step == .home && model.problem!.contains("没有运行"))
    await model.open(.pin)
    precondition(model.step == .home)
    let service = Service()
    service.start(path)
    await model.refresh()
    precondition(model.status?.on == false && !model.isOn && model.problem == nil)
    print("PASS service not running, then found")

    // A PIN: too short, corrected, entered differently, entered twice; a wrong password asks again without a new PIN
    await model.open(.pin)
    precondition(model.step == .enter(.pin))
    pin("12x3")
    model.next()
    precondition(model.step == .enter(.pin) && model.digits == 3)
    pin("99"); model.deleteDigit(); model.deleteDigit(); pin("4")
    model.next()
    precondition(model.step == .again(.pin) && model.digits == 0)
    precondition(model.pinRoom == 4)   // a slide over the digits ends with the PIN's last one
    model.type(UInt8(ascii: "1")); model.type(UInt8(ascii: "2"))
    model.unfinishedLine()
    precondition(model.digits == 0 && model.pinRoom == 4 && model.step == .again(.pin) && model.problem!.contains("2 位"))
    pin("1235")
    precondition(model.pinRoom == 8 && model.step == .enter(.pin) && model.problem!.contains("不一样") && model.shakes == 2)
    pin("1234"); model.next(); pin("1234")
    precondition(model.step == .password(.set(.pin)))
    precondition(model.submit(password: "".utf8) == nil)
    await model.submit(password: "wrong".utf8)?.value
    precondition(model.step == .password(.set(.pin)) && model.problem!.contains("密码不对") && service.pin == nil && changes == 0)
    await model.submit(password: service.password.utf8)?.value
    guard case .done(let first) = model.step else { fatalError("\(model.step) \(model.problem ?? "")") }
    precondition(service.pin == "1234" && model.isOn && first.contains("PIN 已设置") && first.contains("自动登录已随之关闭") && changes == 1)
    precondition(service.requests.allSatisfy { $0["username"] as? String == NSUserName() })
    print("PASS PIN set after a short, a different and a wrong-password try; JSON quoting; the automatic login's end is said")

    // A pattern, and which one shows first
    model.cancel()
    model.start(.pattern)
    model.draw([0, 1, 2])
    precondition(model.step == .enter(.pattern) && model.problem!.contains("4"))
    model.draw([0, 1, 2, 5]); model.draw([0, 1, 2, 5, 8])
    precondition(model.step == .enter(.pattern) && model.problem!.contains("不一样"))
    model.draw([0, 1, 2, 5]); model.draw([0, 1, 2, 5])
    native = true
    await model.refresh()
    await model.submit(password: service.password.utf8)?.value
    guard case .done(let second) = model.step else { fatalError() }
    precondition(service.pattern == "0-1-2-5" && !second.contains("自动登录") && second.contains("macOS 锁屏"))
    await model.setDefault(.pattern)
    precondition(model.status?.defaultMode == "pattern")
    model.setPrefersNative(false)
    precondition(!native && !model.prefersNative)
    print("PASS pattern set, shown first, Apple's lock screen preferred and not")

    // Off without a password from the installed app; with the automatic login, or from another place, the password is asked
    model.cancel()
    await model.switchOff(restoringAutoLogin: false)
    precondition(!service.on && !model.isOn && model.hasSecret && model.canRestoreAutoLogin)
    model.cancel()
    await model.switchOn()
    precondition(service.on && model.isOn)
    service.trusted = false
    await model.switchOff(restoringAutoLogin: false)
    precondition(model.step == .password(.switchOff(autoLogin: false)) && model.problem == nil && service.on)
    model.cancel()
    await model.switchOff(restoringAutoLogin: true)
    precondition(model.step == .password(.switchOff(autoLogin: true)) && service.on)
    service.autoLoginComesBack = false
    await model.submit(password: service.password.utf8)?.value
    guard case .done(let lost) = model.step else { fatalError() }
    precondition(!service.on && lost.contains("没有恢复") && model.canRestoreAutoLogin)
    service.autoLoginComesBack = true
    await model.switchOff(restoringAutoLogin: true)
    await model.submit(password: service.password.utf8)?.value
    guard case .done(let restored) = model.step else { fatalError() }
    precondition(service.autoLogin && restored.contains("自动登录已恢复") && !model.canRestoreAutoLogin)
    print("PASS off, on, off with the password, the automatic login back and not back")

    // Lock-out, a login plug-in that does not load, no answer, and a window closed while the service works
    service.lockedOut = true
    await model.open()
    precondition(model.status!.passwordOnly)
    model.clearTries()
    await model.submit(password: service.password.utf8)?.value
    precondition(!service.lockedOut && !model.status!.passwordOnly)
    service.pluginLoads = false
    model.start(.pin); pin("2468"); model.next(); pin("2468")
    await model.submit(password: service.password.utf8)?.value
    precondition(model.step == .home && model.problem!.contains("锁屏没有切换成功") && model.problem!.contains("does not load"))
    service.pluginLoads = true
    service.wait = 0.3
    model.start(.pin); pin("13579"); model.next(); pin("13579")
    let slow = model.submit(password: service.password.utf8)
    try? await Task.sleep(for: .milliseconds(100))
    precondition(model.step == .working)
    model.cancel()
    model.start(.pin); pin("55")
    await slow?.value
    precondition(model.step == .enter(.pin) && model.digits == 2 && service.pin == "13579")
    service.wait = 0
    service.silent = true
    var reply: NSString?
    precondition(PianoTouchLockAsk("status", nil, nil, nil, 1, &reply) == .noReply && reply == nil)
    service.silent = false
    print("PASS lock-out ended, plug-in refused, window closed while the service works, no reply in time")

    // The guide's model on the same socket: no password member at all where the service agrees, and the password's page where it does not.
    // The settings' own model asks for it as ever.
    for vouches in [true, false] {
      (service.on, service.pin, service.pattern, service.autoLogin, service.vouches, service.requests) = (false, nil, nil, true, vouches, [])
      defaults.removePersistentDomain(forName: suite)
      let guide = PianoTouchLockModel(native: ({ false }, { _ in true }), defaults: defaults, firstStart: true)
      await guide.openGuide()
      precondition(guide.step == .enter(.pattern))
      guide.draw([0, 3, 6, 7]); guide.draw([0, 3, 6, 7])
      while guide.step == .working { try? await Task.sleep(for: .milliseconds(20)) }
      let sent = service.lock.withLock { service.requests }
      precondition(sent.count == 1 && sent[0]["cmd"] as? String == "setup_pattern" && sent[0]["secret"] as? String == "0-3-6-7" && sent[0]["password"] == nil)
      if vouches {
        guard case .done(let text) = guide.step else { fatalError("\(guide.step)") }
        precondition(text.contains("自动登录已随之关闭") && guide.isOn && guide.canRestoreAutoLogin)
        await guide.openGuide()
        precondition(guide.step == .home && guide.problem == nil)   // set: nothing to draw
      } else {
        precondition(guide.step == .password(.set(.pattern)) && guide.problem == nil && service.pattern == nil)
        await guide.submit(password: service.password.utf8)?.value
        precondition(service.pattern == "0-3-6-7" && guide.isOn)
      }
      guide.leaveGuide()
      precondition(guide.step == .home)
    }
    (service.on, service.pin, service.pattern, service.autoLogin, service.vouches) = (false, nil, nil, true, true)
    await model.open(.pin)
    pin("1234"); model.next(); pin("1234")
    precondition(model.step == .password(.set(.pin)) && service.pin == nil)
    model.cancel()
    print("PASS the guide's first pattern: without a password, or with it when the service wants it; the settings ask as before")

    // The buffer: exact, equal, moved and wiped
    let a = PianoSecret(), b = PianoSecret()
    a.set("1234".utf8); b.set("1235".utf8)
    precondition(!a.matches(b))
    b.take(a)
    precondition(a.isEmpty && a.withCString { p in (0..<PianoSecret.capacity).allSatisfy { p[$0] == 0 } } && b.withCString { String(cString: $0) } == "1234")
    // Nothing the user typed is in this app's preferences
    let kept = "\(defaults.persistentDomain(forName: suite) ?? [:])"
    precondition(!kept.contains("1234") && !kept.contains("密码"))
    for chinese in [true, false] {
      PianoL10n.overrideIsChinese = chinese
      for code in ["invalid_macos_password", "unauthorized", "invalid_pin_format", "invalid_pattern_format", "vault_missing", "enable_authdb_failed", "disable_authdb_failed", "rng_failed"] {
        precondition(PianoTouchLockReply.refused(code: code, detail: "").problem!.count > 8)
      }
    }
    print("PASS buffer wiped, nothing stored, every refusal has a sentence")
    service.stop()
    unlink(path)
  }
}
