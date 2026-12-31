// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// 触控锁屏: the state now, a PIN or a pattern set with the lock screen's own keys and grid (../../piano-unlock/Plugin), and the way back.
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
    box.field.font = .systemFont(ofSize: 16)
    box.field.controlSize = .large
    box.field.bezelStyle = .roundedBezel
    box.field.placeholderString = PianoL10n.s(en: "Mac login password", zh: "Mac 登录密码")
    box.field.setAccessibilityIdentifier("touchlock.password")
    DispatchQueue.main.async { [field = box.field] in field.window?.makeFirstResponder(field) }
    return box.field
  }
  func updateNSView(_ view: NSSecureTextField, context: Context) { box.submit = submit }
}

struct PianoTouchLockView: View {
  @Bindable var model: PianoTouchLockModel
  let close: () -> Void
  @State private var passwordBox = PianoMacPasswordField.Box()

  var body: some View {
    VStack(alignment: .leading, spacing: 16) {
      switch model.step {
      case .home: home
      case .enter(let method): entry(method, again: false)
      case .again(let method): entry(method, again: true)
      case .password(let job): password(job)
      case .working: working
      case .done(let text): done(text)
      }
    }
    .controlSize(.large)
    .padding(22)
    .frame(width: 440)
    .fixedSize(horizontal: false, vertical: true)
  }

  // MARK: The start page

  private var title: String {
    guard let status = model.status else { return PianoL10n.s(en: "Touch Lock: state unknown", zh: "触控锁屏：状态未知") }
    guard model.isOn else { return PianoL10n.s(en: "Touch Lock is off", zh: "触控锁屏已关闭") }
    switch (status.pin, status.pattern) {
    case (true, true): return PianoL10n.s(en: "Touch Lock is on: PIN and pattern", zh: "触控锁屏已开启：PIN 与手势")
    case (true, false): return PianoL10n.s(en: "Touch Lock is on: PIN", zh: "触控锁屏已开启：PIN")
    default: return PianoL10n.s(en: "Touch Lock is on: pattern", zh: "触控锁屏已开启：手势")
    }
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
    if !model.isOn, model.hasSecret { return PianoL10n.s(en: "The PIN or pattern is still stored.", zh: "之前设置的 PIN 或手势还保存着。") }
    return nil
  }

  @ViewBuilder private var home: some View {
    HStack(spacing: 14) {
      Image(systemName: model.isOn ? "lock.shield.fill" : "lock.open.display")
        .font(.system(size: 34)).foregroundStyle(model.isOn ? .green : .secondary).frame(width: 46)
      VStack(alignment: .leading, spacing: 3) {
        Text(title).font(.title3.weight(.semibold))
        if let detail { Text(detail).font(.callout).foregroundStyle(.secondary) }
      }
      .fixedSize(horizontal: false, vertical: true)
    }
    .accessibilityElement(children: .combine)
    .accessibilityIdentifier("touchlock.state")
    problemLine
    if let status = model.status {
      HStack(spacing: 10) {
        methodButton("circle.grid.3x3.fill", status.pin ? PianoL10n.s(en: "Change PIN", zh: "更改 PIN") : PianoL10n.s(en: "Set a PIN", zh: "设置 PIN"),
                     identifier: "touchlock.setPin") { model.start(.pin) }
        methodButton("point.topleft.down.to.point.bottomright.curvepath", status.pattern ? PianoL10n.s(en: "Change Pattern", zh: "更改手势") : PianoL10n.s(en: "Set a Pattern", zh: "设置手势"),
                     identifier: "touchlock.setPattern") { model.start(.pattern) }
      }
      if status.passwordOnly || status.wait > 0 {
        Button(PianoL10n.s(en: "End the Lock-Out…", zh: "解除锁定…")) { model.clearTries() }.accessibilityIdentifier("touchlock.clearTries")
      }
      if status.pin && status.pattern {
        Picker(PianoL10n.s(en: "Shown first", zh: "锁屏先显示"), selection: Binding(
          get: { PianoTouchLockModel.Method(rawValue: status.defaultMode) ?? .pin }, set: { method in Task { await model.setDefault(method) } })) {
          Text("PIN").tag(PianoTouchLockModel.Method.pin)
          Text(PianoL10n.s(en: "Pattern", zh: "手势")).tag(PianoTouchLockModel.Method.pattern)
        }
        .pickerStyle(.segmented).accessibilityIdentifier("touchlock.default")
      }
      PianoFaceUnlockView()
      Toggle(isOn: Binding(get: { model.prefersNative }, set: { model.setPrefersNative($0) })) {
        Text(PianoL10n.s(en: "Prefer Apple's lock screen", zh: "优先使用 macOS 自带锁屏"))
        Text(PianoL10n.s(en: "A locked screen then takes the Mac password; the PIN and pattern show at login only.", zh: "打开后，锁屏时用 Mac 密码解锁；PIN 和手势只在开机登录时出现。"))
      }
      .accessibilityIdentifier("touchlock.native")
      Text(PianoL10n.s(
        en: "Switching the touch lock on ends macOS's automatic login: after a restart the tablet waits for the PIN, the pattern or the Mac password.",
        zh: "开启触控锁屏会关闭 macOS 的自动登录：重启后要用 PIN、手势或 Mac 密码才能进入桌面。"))
        .font(.callout).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
      HStack {
        if model.isOn {
          Button(PianoL10n.s(en: "Switch Off", zh: "关闭触控锁屏"), role: .destructive) { Task { await model.switchOff(restoringAutoLogin: false) } }
            .accessibilityIdentifier("touchlock.off")
          if model.canRestoreAutoLogin {
            Button(PianoL10n.s(en: "Off, with Automatic Login…", zh: "关闭并恢复自动登录…")) { Task { await model.switchOff(restoringAutoLogin: true) } }
              .accessibilityIdentifier("touchlock.offAutoLogin")
          }
        } else if model.hasSecret {
          Button(PianoL10n.s(en: "Switch On", zh: "重新开启")) { Task { await model.switchOn() } }.accessibilityIdentifier("touchlock.on")
        }
        Spacer()
        closeButton
      }
    } else {
      HStack {
        Button(PianoL10n.s(en: "Try Again", zh: "重试")) { Task { await model.refresh() } }.accessibilityIdentifier("touchlock.retry")
        Spacer()
        closeButton
      }
    }
  }

  private var closeButton: some View {
    Button(PianoL10n.s(en: "Done", zh: "完成")) { close() }.keyboardShortcut(.cancelAction).accessibilityIdentifier("touchlock.close")
  }

  private func methodButton(_ symbol: String, _ text: String, identifier: String, action: @escaping () -> Void) -> some View {
    Button(action: action) {
      Label(text, systemImage: symbol).font(.system(size: 14, weight: .semibold)).frame(maxWidth: .infinity, minHeight: 34)
    }
    .accessibilityIdentifier(identifier)
  }

  @ViewBuilder private var problemLine: some View {
    if let problem = model.problem {
      Label(problem, systemImage: "exclamationmark.triangle.fill").foregroundStyle(.red)
        .fixedSize(horizontal: false, vertical: true)
        .modifier(PianoShakeEffect(animatableData: CGFloat(model.shakes)))
        .animation(.linear(duration: 0.4), value: model.shakes)
        .accessibilityIdentifier("touchlock.problem")
    }
  }

  // MARK: Entering a PIN or a pattern

  @ViewBuilder private func entry(_ method: PianoTouchLockModel.Method, again: Bool) -> some View {
    Text(method == .pin
         ? (again ? PianoL10n.s(en: "Enter the PIN Again", zh: "再输入一次 PIN") : PianoL10n.s(en: "New PIN, 4 to 8 Digits", zh: "输入新 PIN（4 到 8 位）"))
         : (again ? PianoL10n.s(en: "Draw the Pattern Again", zh: "再画一次手势") : PianoL10n.s(en: "Draw a Pattern, at Least 4 Dots", zh: "画出新手势（至少 4 个点）")))
      .font(.title3.weight(.semibold))
    problemLine
    Group {
      if method == .pin { keypad } else {
        PianoPatternGridView(gridSize: 280, hideTrail: false, isDisabled: false, isError: false) { model.draw($0) }
          .accessibilityIdentifier("touchlock.grid")
      }
    }
    .padding(18)
    .frame(maxWidth: .infinity)
    .background(LinearGradient(colors: [Color(red: 0.13, green: 0.17, blue: 0.30), Color(red: 0.05, green: 0.07, blue: 0.13)], startPoint: .top, endPoint: .bottom),
                in: RoundedRectangle(cornerRadius: 18))
    .environment(\.colorScheme, .dark)
    HStack {
      cancelButton
      Spacer()
      if method == .pin, !again {
        Button(PianoL10n.s(en: "Continue", zh: "继续")) { model.next() }
          .buttonStyle(.borderedProminent).keyboardShortcut(.defaultAction).disabled(!model.pinReady).accessibilityIdentifier("touchlock.next")
      }
    }
  }

  private var cancelButton: some View {
    Button(PianoL10n.s(en: "Cancel", zh: "取消")) { model.cancel() }.keyboardShortcut(.cancelAction).accessibilityIdentifier("touchlock.cancel")
  }

  private var keypad: some View {
    let letters = ["", "ABC", "DEF", "GHI", "JKL", "MNO", "PQRS", "TUV", "WXYZ"]
    return VStack(spacing: 14) {
      HStack(spacing: 12) {
        ForEach(0..<max(4, model.digits), id: \.self) { i in
          Circle().strokeBorder(.white.opacity(0.7), lineWidth: 1.2).background(Circle().fill(i < model.digits ? .white : .clear)).frame(width: 13, height: 13)
        }
      }
      .frame(height: 20)
      .accessibilityElement()
      .accessibilityLabel(PianoL10n.s(en: "\(model.digits) digits entered", zh: "已输入 \(model.digits) 位"))
      .accessibilityIdentifier("touchlock.digits")
      LazyVGrid(columns: Array(repeating: GridItem(.fixed(66), spacing: 18), count: 3), spacing: 12) {
        ForEach(1..<10, id: \.self) { key("\($0)", letters[$0 - 1]) }
        Color.clear.frame(width: 66, height: 66)
        key("0", "")
        Button { model.deleteDigit() } label: {
          Image(systemName: "delete.left").font(.system(size: 22)).foregroundStyle(.white).frame(width: 66, height: 66).contentShape(Circle())
        }
        .buttonStyle(.plain).disabled(model.digits == 0)
        .accessibilityLabel(PianoL10n.s(en: "Delete", zh: "删除")).accessibilityIdentifier("touchlock.delete")
      }
      .frame(width: 66 * 3 + 36)
    }
    .focusable()
    .focusEffectDisabled()
    .onKeyPress(phases: .down) { press in   // the keyboard cover's digits
      if press.key == .delete { model.deleteDigit(); return .handled }
      guard let digit = press.characters.utf8.first, press.characters.utf8.count == 1, digit >= 0x30, digit <= 0x39 else { return .ignored }
      model.type(digit)
      return .handled
    }
  }

  private func key(_ digit: String, _ letters: String) -> some View {
    PianoPinDigitKey(digit: digit, letters: letters, diameter: 66, hideTrace: false, disabled: false) { model.type(digit.utf8.first!) }
      .accessibilityElement(children: .ignore)
      .accessibilityLabel(digit)
      .accessibilityAddTraits(.isButton)
      .accessibilityIdentifier("touchlock.key\(digit)")
      .accessibilityAction { model.type(digit.utf8.first!) }
  }

  // MARK: The password, the wait and the result

  @ViewBuilder private func password(_ job: PianoTouchLockModel.Job) -> some View {
    Text(PianoL10n.s(en: "Confirm with the Mac Password", zh: "用 Mac 登录密码确认")).font(.title3.weight(.semibold))
    Text({
      switch job {
      case .set: return PianoL10n.s(
        en: "The unlock service stores it encrypted, so that the PIN or pattern can log you in. This app does not keep it.",
        zh: "解锁服务会把密码加密保存，这样 PIN 或手势才能替你登录。本应用不会保留它。")
      case .clearTries, .switchOn, .switchOff: return PianoL10n.s(en: "The unlock service asks for it before it changes how the tablet unlocks.", zh: "更改解锁方式前，解锁服务需要确认是你本人。")
      }
    }() as String)
      .font(.callout).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
    PianoMacPasswordField(submit: { bytes in
      // The bytes are taken over before this returns; the field's own copy is wiped behind it.
      model.submit(password: bytes)
    }, box: passwordBox)
    problemLine
    HStack {
      cancelButton
      Spacer()
      Button(PianoL10n.s(en: "Confirm", zh: "确认")) { passwordBox.send() }.buttonStyle(.borderedProminent).accessibilityIdentifier("touchlock.confirm")
    }
  }

  private var working: some View {
    HStack(spacing: 14) {
      ProgressView()
      Text(PianoL10n.s(en: "The unlock service is working. This can take up to a minute.", zh: "解锁服务正在处理，最长可能需要一分钟。"))
        .fixedSize(horizontal: false, vertical: true)
    }
    .frame(maxWidth: .infinity, minHeight: 120)
  }

  @ViewBuilder private func done(_ text: String) -> some View {
    HStack(alignment: .top, spacing: 14) {
      Image(systemName: "checkmark.circle.fill").font(.system(size: 34)).foregroundStyle(.green)
      Text(text).fixedSize(horizontal: false, vertical: true).frame(maxWidth: .infinity, minHeight: 60, alignment: .leading)
        .accessibilityIdentifier("touchlock.result")
    }
    HStack {
      Button(PianoL10n.s(en: "Back", zh: "返回")) { model.cancel() }.accessibilityIdentifier("touchlock.back")
      Spacer()
      Button(PianoL10n.s(en: "Done", zh: "完成")) { close() }.buttonStyle(.borderedProminent).keyboardShortcut(.defaultAction).accessibilityIdentifier("touchlock.close")
    }
  }
}

/// One window. Closing it forgets what was typed.
@MainActor
final class PianoTouchLockWindow: NSObject, NSWindowDelegate {
  let model = PianoTouchLockModel()
  private var window: NSWindow?

  func present(_ method: PianoTouchLockModel.Method? = nil) {
    if window == nil {
      let host = NSHostingController(rootView: PianoTouchLockView(model: model) { [weak self] in self?.window?.close() })
      let made = NSWindow(contentViewController: host)
      made.title = PianoL10n.s(en: "Touch Lock", zh: "触控锁屏")
      made.styleMask = [.titled, .closable]
      made.isReleasedWhenClosed = false
      made.identifier = NSUserInterfaceItemIdentifier("touchlock.window")
      made.delegate = self
      window = made
    }
    Task { await model.open(method) }
    NSApp.activate(ignoringOtherApps: true)
    if let window, !window.isVisible, let area = (window.screen ?? NSScreen.main)?.visibleFrame {
      // High on the screen: the on-screen keyboard comes up from below for the password.
      window.setFrameTopLeftPoint(NSPoint(x: area.midX - window.frame.width / 2, y: area.maxY - 24))
    }
    window?.makeKeyAndOrderFront(nil)
  }

  func windowWillClose(_ notification: Notification) { model.cancel() }
}
