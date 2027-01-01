// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// 触控锁屏: the state now, a PIN or a pattern set with the lock screen's own keys and grid (../../piano-unlock/Plugin), and the way back. A page of the settings window.
// The pad, the password's page and the wait are views of their own: the welcome guide (../Onboarding) sets the first PIN or pattern with them.
import AppKit
import SwiftUI

/// The Mac password. It is read from the field once, when it is sent, and the field is emptied then.
private struct PianoMacPasswordField: NSViewRepresentable {
  let submit: ([UInt8]) -> Void
  let box: Box

  @MainActor final class Box: NSObject, NSTextFieldDelegate {
    let field = NSSecureTextField()
    var submit: ([UInt8]) -> Void = { _ in }

    func send() {
      var bytes = Array(field.stringValue.utf8)
      field.stringValue = ""
      submit(bytes)
      bytes.withUnsafeMutableBytes { PianoTouchLockWipe($0.baseAddress!, $0.count) }
    }
    func control(_ control: NSControl, textView: NSTextView, doCommandBy selector: Selector) -> Bool {
      guard selector == #selector(NSResponder.insertNewline(_:)) else { return false }
      send()
      return true
    }
  }

  func makeNSView(context: Context) -> NSSecureTextField {
    box.submit = submit
    box.field.delegate = box
    box.field.stringValue = ""
    box.field.font = .systemFont(ofSize: 18)
    box.field.isBordered = false
    box.field.drawsBackground = false
    box.field.focusRingType = .none
    box.field.placeholderString = PianoL10n.s(en: "Mac login password", zh: "Mac 登录密码")
    box.field.setAccessibilityIdentifier("touchlock.password")
    DispatchQueue.main.async { [field = box.field] in field.window?.makeFirstResponder(field) }
    return box.field
  }
  func updateNSView(_ view: NSSecureTextField, context: Context) { box.submit = submit }
}

struct PianoTouchLockProblem: View {
  let model: PianoTouchLockModel

  var body: some View {
    if let problem = model.problem {
      Label(problem, systemImage: "exclamationmark.triangle.fill").foregroundStyle(.red)
        .fixedSize(horizontal: false, vertical: true)
        .modifier(PianoShakeEffect(animatableData: CGFloat(model.shakes)))
        .animation(.linear(duration: 0.4), value: model.shakes)
        .accessibilityIdentifier("touchlock.problem")
    }
  }
}

/// The keys for a new PIN, or the board for a new pattern.
struct PianoTouchLockPad: View {
  let model: PianoTouchLockModel
  let method: PianoTouchLockModel.Method
  var key: CGFloat = 66

  var body: some View {
    Group {
      if method == .pin { keypad } else {
        PianoPatternGridView(gridSize: 280, hideTrail: false, isDisabled: false, isError: false) { model.draw($0) }
          .accessibilityIdentifier("touchlock.grid")
      }
    }
    .padding(16)
    .frame(maxWidth: .infinity)
    .background(LinearGradient(colors: [Color(red: 0.13, green: 0.17, blue: 0.30), Color(red: 0.05, green: 0.07, blue: 0.13)], startPoint: .top, endPoint: .bottom),
                in: RoundedRectangle(cornerRadius: 18))
    .environment(\.colorScheme, .dark)
  }

  private var keypad: some View {
    VStack(spacing: 14) {
      HStack(spacing: 12) {
        ForEach(0..<max(4, model.digits), id: \.self) { i in
          Circle().strokeBorder(.white.opacity(0.7), lineWidth: 1.2).background(Circle().fill(i < model.digits ? .white : .clear)).frame(width: 13, height: 13)
        }
      }
      .frame(height: 20)
      .accessibilityElement()
      .accessibilityLabel(PianoL10n.s(en: "\(model.digits) digits entered", zh: "已输入 \(model.digits) 位"))
      .accessibilityIdentifier("touchlock.digits")
      PianoPinDigitPad(layout: PianoPinPadLayout(keyDiameter: key, columnGap: 18, rowGap: 12), hideTrace: false, isError: false,
                       room: { model.pinRoom }, onDigit: { model.type(UInt8(ascii: "0") + UInt8($0)) },
                       onUnfinishedLine: { model.unfinishedLine() }) {} trailing: {
        Button { model.deleteDigit() } label: {
          Image(systemName: "delete.left").font(.system(size: 22)).foregroundStyle(.white).frame(width: key, height: key).contentShape(Circle())
        }
        .buttonStyle(.plain).disabled(model.digits == 0)
        .accessibilityLabel(PianoL10n.s(en: "Delete", zh: "删除")).accessibilityIdentifier("touchlock.delete")
      }
      Text(PianoL10n.s(en: "Tap the digits, or slide over them in one line", zh: "可以点按，也可以一笔划过数字"))
        .font(.callout).foregroundStyle(.white.opacity(0.72))
    }
    .focusable()
    .focusEffectDisabled()
    .onKeyPress(phases: .down) { press in   // the keyboard cover's digits
      if press.characters == "\u{7f}" { model.deleteDigit(); return .handled }   // not .delete, which is U+0008
      guard let digit = press.characters.utf8.first, press.characters.utf8.count == 1, digit >= 0x30, digit <= 0x39 else { return .ignored }
      model.type(digit)
      return .handled
    }
  }
}

/// The Mac password, for what the service does not do without it.
struct PianoTouchLockPassword: View {
  let model: PianoTouchLockModel
  let job: PianoTouchLockModel.Job
  let cancel: () -> Void
  @State private var box = PianoMacPasswordField.Box()

  var body: some View {
    VStack(alignment: .leading, spacing: 14) {
      Text(PianoL10n.s(en: "Confirm with the Mac Password", zh: "用 Mac 登录密码确认")).font(.system(size: 20, weight: .semibold))
      Text({
        switch job {
        case .set: return PianoL10n.s(
          en: "The unlock service stores it encrypted, so that the PIN or pattern can log you in. This app does not keep it.",
          zh: "解锁服务会把密码加密保存，这样 PIN 或手势才能替你登录。本应用不会保留它。")
        case .clearTries, .switchOn, .switchOff: return PianoL10n.s(en: "The unlock service asks for it before it changes how the tablet unlocks.", zh: "更改解锁方式前，解锁服务需要确认是你本人。")
        }
      }() as String)
        .font(.system(size: 14)).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
      PianoMacPasswordField(submit: { bytes in
        // The bytes are taken over before this returns; the field's own copy is wiped behind it.
        model.submit(password: bytes)
      }, box: box)
      .pianoFieldBox()
      PianoTouchLockProblem(model: model)
      HStack(spacing: 12) {
        PianoPill(id: "touchlock.cancel", title: PianoL10n.s(en: "Cancel", zh: "取消"), act: cancel).keyboardShortcut(.cancelAction)
        PianoPill(id: "touchlock.confirm", title: PianoL10n.s(en: "Confirm", zh: "确认"), primary: true) { box.send() }
      }
    }
  }
}

struct PianoTouchLockWait: View {
  var body: some View {
    HStack(spacing: 14) {
      ProgressView()
      Text(PianoL10n.s(en: "The unlock service is working. This can take up to a minute.", zh: "解锁服务正在处理，最长可能需要一分钟。"))
        .fixedSize(horizontal: false, vertical: true)
    }
    .frame(maxWidth: .infinity, minHeight: 120)
  }
}

struct PianoTouchLockView: View {
  let model: PianoTouchLockModel
  let face: PianoFaceModel

  var body: some View {
    VStack(alignment: .leading, spacing: model.step == .home ? 20 : 14) {
      if face.step != .home { PianoFaceUnlockView(model: face) } else {
        switch model.step {
        case .home: home
        case .enter(let method): entry(method, again: false)
        case .again(let method): entry(method, again: true)
        case .password(let job): PianoTouchLockPassword(model: model, job: job) { model.cancel() }
        case .working: PianoTouchLockWait()
        case .done(let text): done(text)
        }
      }
    }
    .frame(maxWidth: .infinity, alignment: .leading)
  }

  // MARK: The start page

  /// What unlocks the tablet now.
  private var methods: String {
    var names: [String] = []
    if model.status?.pin == true { names.append("PIN") }
    if model.status?.pattern == true { names.append(PianoL10n.s(en: "pattern", zh: "手势")) }
    if face.status?.enrolled == true { names.append(PianoL10n.s(en: "face", zh: "面容")) }
    return names.joined(separator: PianoL10n.s(en: ", ", zh: "、"))
  }

  private var title: String {
    guard model.status != nil else { return PianoL10n.s(en: "State not known", zh: "读不到状态") }
    if model.isOn { return PianoL10n.s(en: "On: \(methods)", zh: "已打开：\(methods)") }
    return model.hasSecret ? PianoL10n.s(en: "Switched off", zh: "已关闭") : PianoL10n.s(en: "Not set up yet", zh: "还没有打开")
  }

  private var detail: String? {
    guard let status = model.status else { return nil }
    if status.damaged { return PianoL10n.s(en: "The stored PIN or pattern cannot be read. Set it again.", zh: "已保存的 PIN 或手势无法读取，请重新设置。") }
    if status.passwordOnly {
      return PianoL10n.s(en: "Locked out: too many wrong tries, so the lock screen takes the Mac password only.", zh: "已锁定：输错次数太多，锁屏现在只接受 Mac 密码。")
    }
    if status.wait > 0 {
      return PianoL10n.s(en: "Locked out after wrong tries: \(status.wait) s until the next one.", zh: "已锁定：输错次数过多，\(status.wait) 秒后才能再试。")
    }
    if model.isOn { return PianoL10n.s(en: "The Mac password always works too.", zh: "Mac 密码始终也能解锁。") }
    if model.hasSecret { return PianoL10n.s(en: "The PIN or pattern is still stored.", zh: "之前设置的 PIN 或手势还保存着。") }
    return PianoL10n.s(en: "With a PIN or a pattern your finger unlocks the tablet.", zh: "设置 PIN 或手势后，锁屏时用手指就能解锁。")
  }

  private var stateLabel: some View {
    HStack(spacing: 16) {
      Image(systemName: model.isOn ? "lock.shield.fill" : "lock.open.display").font(.system(size: 32)).foregroundStyle(model.isOn ? .green : .secondary).frame(width: 48)
      VStack(alignment: .leading, spacing: 4) {
        Text(title).font(.system(size: 19, weight: .semibold))
        if let detail { Text(detail).font(.system(size: 14)).foregroundStyle(.secondary) }
      }
      .multilineTextAlignment(.leading).fixedSize(horizontal: false, vertical: true)
      Spacer(minLength: 0)
    }
    .padding(.horizontal, 16).padding(.vertical, 12).frame(minHeight: 72)
    .accessibilityElement(children: .combine)
  }

  @ViewBuilder private var home: some View {
    PianoGroup {
      if model.hasSecret {   // one switch for the whole
        Toggle(isOn: Binding(get: { model.isOn }, set: { on in Task { if on { await model.switchOn() } else { await model.switchOff(restoringAutoLogin: false) } } })) { stateLabel }
          .toggleStyle(PianoSwitchStyle())
          .accessibilityIdentifier(model.isOn ? "touchlock.off" : "touchlock.on")
      } else {
        stateLabel.accessibilityIdentifier("touchlock.state")
      }
    }
    problemLine
    if let status = model.status {
      if !model.hasSecret {   // the user must know this before the first "设置…"
        PianoNote(text: PianoL10n.s(
          en: "Switching the touch lock on ends macOS's automatic login: after a restart the tablet waits for the PIN, the pattern or the Mac password.",
          zh: "打开触控锁屏会关闭自动登录：重启后要用 PIN、手势或 Mac 密码才能进入桌面。"), color: .primary)
      }
      PianoGroup(header: PianoL10n.s(en: "Ways to unlock", zh: "解锁方式")) {
        PianoRowLabel(title: "PIN", note: PianoL10n.s(en: "4 to 8 digits: tap them, or draw over them in one stroke", zh: "4 到 8 位数字，可以点按，也可以一笔划过"), minHeight: 72) {
          PianoPill(id: "touchlock.setPin", title: status.pin ? PianoL10n.s(en: "Change…", zh: "更改…") : PianoL10n.s(en: "Set…", zh: "设置…"), primary: !model.hasSecret) { model.start(.pin) }
        }
        PianoLine()
        PianoRowLabel(title: PianoL10n.s(en: "Pattern", zh: "手势"), note: PianoL10n.s(en: "A line over nine dots that joins at least 4", zh: "在九个点上画线，至少连 4 个点"), minHeight: 72) {
          PianoPill(id: "touchlock.setPattern", title: status.pattern ? PianoL10n.s(en: "Change…", zh: "更改…") : PianoL10n.s(en: "Set…", zh: "设置…")) { model.start(.pattern) }
        }
        PianoLine()
        PianoFaceUnlockView(model: face)
      }
      if status.pin && status.pattern {
        PianoGroup(header: PianoL10n.s(en: "The lock screen shows first", zh: "锁屏先显示")) {
          PianoChoiceRow(id: "touchlock.first.pin", title: "PIN", chosen: status.defaultMode != "pattern") { Task { await model.setDefault(.pin) } }
          PianoLine()
          PianoChoiceRow(id: "touchlock.first.pattern", title: PianoL10n.s(en: "Pattern", zh: "手势"), chosen: status.defaultMode == "pattern") { Task { await model.setDefault(.pattern) } }
        }
      }
      PianoGroup(header: PianoL10n.s(en: "Lock screen", zh: "锁屏界面"),
                 footer: model.prefersNative && model.isOn ? PianoL10n.s(en: "With macOS's lock screen the PIN and pattern show at login only, after a restart.", zh: "选 macOS 锁屏时，PIN 和手势只在重启后的登录画面出现。") : nil) {
        PianoChoiceRow(id: "touchlock.screen.tablet", title: PianoL10n.s(en: "Tablet lock screen (PIN, pattern, face)", zh: "平板锁屏（PIN、手势、面容）"),
                       chosen: !model.prefersNative) { model.setPrefersNative(false) }
        PianoLine()
        PianoChoiceRow(id: "touchlock.screen.macos", title: PianoL10n.s(en: "macOS lock screen (Mac password, no face)", zh: "macOS 锁屏（Mac 密码，不用面容）"),
                       chosen: model.prefersNative) { model.setPrefersNative(true) }
      }
      if status.passwordOnly || status.wait > 0 || (model.isOn && model.canRestoreAutoLogin) {
        PianoGroup {
          if status.passwordOnly || status.wait > 0 {
            PianoLinkRow(id: "touchlock.clearTries", title: PianoL10n.s(en: "End the lock-out…", zh: "解除锁定…")) { model.clearTries() }
          }
          if model.isOn, model.canRestoreAutoLogin {
            if status.passwordOnly || status.wait > 0 { PianoLine() }
            PianoLinkRow(id: "touchlock.offAutoLogin", title: PianoL10n.s(en: "Switch off and log in automatically again…", zh: "关闭触控锁屏，并恢复自动登录…")) {
              Task { await model.switchOff(restoringAutoLogin: true) }
            }
          }
        }
      }
    } else {
      PianoPill(id: "touchlock.retry", title: PianoL10n.s(en: "Try Again", zh: "重试")) { Task { await model.refresh() } }
    }
  }

  private var problemLine: some View { PianoTouchLockProblem(model: model) }

  // MARK: Entering a PIN or a pattern

  private func entry(_ method: PianoTouchLockModel.Method, again: Bool) -> some View {
    ViewThatFits(in: .vertical) {
      VStack(alignment: .leading, spacing: 14) {
        entryTitle(method, again: again)
        problemLine
        PianoTouchLockPad(model: model, method: method)
        entryButtons(method, again: again)
      }
      HStack(alignment: .top, spacing: 20) {   // a display scaled so far up that the keys and the buttons do not fit above each other
        VStack(alignment: .leading, spacing: 14) {
          entryTitle(method, again: again)
          problemLine
          entryButtons(method, again: again)
        }
        PianoTouchLockPad(model: model, method: method)
      }
    }
  }

  private func entryTitle(_ method: PianoTouchLockModel.Method, again: Bool) -> some View {
    Text(method == .pin
         ? (again ? PianoL10n.s(en: "Enter the PIN Again", zh: "再输入一次 PIN") : PianoL10n.s(en: "New PIN, 4 to 8 Digits", zh: "输入新 PIN（4 到 8 位）"))
         : (again ? PianoL10n.s(en: "Draw the Pattern Again", zh: "再画一次手势") : PianoL10n.s(en: "Draw a Pattern, at Least 4 Dots", zh: "画出新手势（至少 4 个点）")))
      .font(.system(size: 20, weight: .semibold)).fixedSize(horizontal: false, vertical: true)
  }

  private func entryButtons(_ method: PianoTouchLockModel.Method, again: Bool) -> some View {
    HStack {
      cancelButton
      Spacer()
      if method == .pin, !again {
        PianoPill(id: "touchlock.next", title: PianoL10n.s(en: "Continue", zh: "继续"), primary: true, enabled: model.pinReady) { model.next() }.keyboardShortcut(.defaultAction)
      }
    }
  }

  private var cancelButton: some View {
    PianoPill(id: "touchlock.cancel", title: PianoL10n.s(en: "Cancel", zh: "取消")) { model.cancel() }.keyboardShortcut(.cancelAction)
  }

  // MARK: The result

  @ViewBuilder private func done(_ text: String) -> some View {
    HStack(alignment: .top, spacing: 14) {
      Image(systemName: "checkmark.circle.fill").font(.system(size: 34)).foregroundStyle(.green)
      Text(text).fixedSize(horizontal: false, vertical: true).frame(maxWidth: .infinity, minHeight: 60, alignment: .leading)
        .accessibilityIdentifier("touchlock.result")
    }
    PianoPill(id: "touchlock.back", title: PianoL10n.s(en: "Done", zh: "完成"), primary: true) { model.cancel() }.keyboardShortcut(.defaultAction)
  }
}
