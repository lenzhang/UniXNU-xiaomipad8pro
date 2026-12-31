// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// 面容解锁, one section of the touch lock window: insert PianoFaceUnlockView() there. It brings its own model.
import AppKit
import SwiftUI

/// Read once, when it is sent; the field is emptied then.
private struct PianoFacePasswordField: NSViewRepresentable {
  let box: Box

  @MainActor final class Box: NSObject, NSTextFieldDelegate {
    let field = NSSecureTextField()
    var submit: ([UInt8]) -> Void = { _ in }

    func send() {
      var bytes = Array(field.stringValue.utf8)
      field.stringValue = ""
      submit(bytes)
      PianoFaceConnection.wipe(&bytes)
    }
    func control(_ control: NSControl, textView: NSTextView, doCommandBy selector: Selector) -> Bool {
      guard selector == #selector(NSResponder.insertNewline(_:)) else { return false }
      send()
      return true
    }
  }

  func makeNSView(context: Context) -> NSSecureTextField {
    box.field.delegate = box
    box.field.stringValue = ""
    box.field.font = .systemFont(ofSize: 16)
    box.field.controlSize = .large
    box.field.bezelStyle = .roundedBezel
    box.field.placeholderString = PianoL10n.s(en: "Mac login password", zh: "Mac 登录密码")
    box.field.setAccessibilityIdentifier("face.password")
    DispatchQueue.main.async { [field = box.field] in field.window?.makeFirstResponder(field) }
    return box.field
  }
  func updateNSView(_ view: NSSecureTextField, context: Context) {}
}

/// The window this is in keeps its views when it is closed, so closing it does not make them disappear.
private struct PianoFaceWindowWatch: NSViewRepresentable {
  let closed: @MainActor () -> Void

  final class Watch: NSView {
    var closed: @MainActor () -> Void = {}
    override func viewWillMove(toWindow next: NSWindow?) {
      NotificationCenter.default.removeObserver(self)
      if let next { NotificationCenter.default.addObserver(self, selector: #selector(windowCloses), name: NSWindow.willCloseNotification, object: next) }
    }
    @objc private func windowCloses() { closed() }
  }
  func makeNSView(context: Context) -> Watch { Watch() }
  func updateNSView(_ view: Watch, context: Context) { view.closed = closed }
}

struct PianoFaceUnlockView: View {
  @State private var model: PianoFaceModel
  @State private var box = PianoFacePasswordField.Box()
  @State private var asksToDelete = false

  @MainActor init(model: PianoFaceModel? = nil) { _model = State(initialValue: model ?? PianoFaceModel()) }

  var body: some View {
    VStack(alignment: .leading, spacing: 12) {
      switch model.step {
      case .home: home
      case .password: password
      case .recording: recording
      }
      if let problem = model.problem {
        Label(problem, systemImage: "exclamationmark.triangle.fill").font(.callout).foregroundStyle(.red)
          .fixedSize(horizontal: false, vertical: true).accessibilityIdentifier("face.problem")
      }
    }
    .controlSize(.large)
    .frame(maxWidth: .infinity, alignment: .leading)
    .task { await model.refresh() }
    .onDisappear { model.cancel() }
    .background(PianoFaceWindowWatch { model.cancel() })
  }

  // MARK: The state

  private var state: String {
    guard let status = model.status else { return PianoL10n.s(en: "Not available: the unlock service does not answer, or is an older one.", zh: "不可用：解锁服务没有回应，或版本较旧。") }
    if !status.secretSet { return PianoL10n.s(en: "Set a PIN or a pattern first; face unlock works beside it.", zh: "请先设置 PIN 或手势，面容解锁与它们一起使用。") }
    if !status.enrolled { return PianoL10n.s(en: "Off. Record your face to unlock by waking the tablet and looking at it.", zh: "未开启。录入面容后，唤醒平板并看向屏幕即可解锁。") }
    if status.paused { return PianoL10n.s(en: "Paused after five faces it did not know. Unlock once with the PIN, pattern or password.", zh: "连续五次不是你本人，已暂停。用 PIN、手势或密码解锁一次即可恢复。") }
    if !status.ready { return PianoL10n.s(en: "On, and works after the next unlock with the PIN, pattern or password.", zh: "已开启；下次用 PIN、手势或密码解锁一次后生效。") }
    return PianoL10n.s(en: "On. Wake the tablet and look at it.", zh: "已开启。唤醒平板并看向屏幕即可解锁。")
  }

  @ViewBuilder private var home: some View {
    HStack(spacing: 14) {
      Image(systemName: model.status?.enrolled == true ? "face.smiling" : "face.dashed").font(.system(size: 28))
        .foregroundStyle(model.status?.ready == true ? .green : .secondary).frame(width: 46)
      VStack(alignment: .leading, spacing: 3) {
        Text(PianoL10n.s(en: "Face Unlock", zh: "面容解锁")).font(.title3.weight(.semibold))
        Text(state).font(.callout).foregroundStyle(.secondary)
      }
      .fixedSize(horizontal: false, vertical: true)
    }
    .accessibilityElement(children: .combine)
    .accessibilityIdentifier("face.state")
    if model.recorded {
      Label(PianoL10n.s(en: "Your face is recorded. Only numbers were stored, no picture.", zh: "面容已录入。只保存了一组数字，没有保存照片。"), systemImage: "checkmark.circle.fill")
        .font(.callout).foregroundStyle(.green).fixedSize(horizontal: false, vertical: true).accessibilityIdentifier("face.recorded")
    }
    if let status = model.status, status.secretSet || status.enrolled {
      Text(Self.caution).font(.callout).fixedSize(horizontal: false, vertical: true).accessibilityIdentifier("face.caution")
      HStack(spacing: 10) {
        Button(status.enrolled ? PianoL10n.s(en: "Record Again…", zh: "重新录入…") : PianoL10n.s(en: "Record My Face…", zh: "录入面容…")) { model.start() }
          .disabled(!status.secretSet).accessibilityIdentifier("face.record")
        if status.enrolled {
          Button(PianoL10n.s(en: "Delete My Face", zh: "删除我的面容"), role: .destructive) { asksToDelete = true }.accessibilityIdentifier("face.delete")
            .confirmationDialog(PianoL10n.s(en: "Delete your face from this tablet?", zh: "从这台平板删除你的面容数据？"), isPresented: $asksToDelete) {
              Button(PianoL10n.s(en: "Delete", zh: "删除"), role: .destructive) { Task { await model.delete() } }.accessibilityIdentifier("face.deleteConfirm")
            }
        }
      }
    }
  }

  static var caution: String {
    PianoL10n.s(en: "This is an ordinary camera: a photo of you can pass, so face unlock is less safe than a password.",
                zh: "这是普通摄像头：用你的照片也可能解锁，所以面容解锁不如密码安全。")
  }

  // MARK: The password, once

  @ViewBuilder private var password: some View {
    Text(PianoL10n.s(en: "Confirm with the Mac Password", zh: "用 Mac 登录密码确认")).font(.title3.weight(.semibold))
    Text(Self.caution).font(.callout).fixedSize(horizontal: false, vertical: true)
    PianoFacePasswordField(box: box)
      .onAppear { box.submit = { model.record(password: $0) } }
    HStack {
      Button(PianoL10n.s(en: "Cancel", zh: "取消")) { model.cancel() }.accessibilityIdentifier("face.cancel")
      Spacer()
      Button(PianoL10n.s(en: "Start the Camera", zh: "打开摄像头")) { box.send() }.buttonStyle(.borderedProminent).accessibilityIdentifier("face.start")
    }
  }

  // MARK: Recording

  private var hint: String {
    if model.picture == nil { return PianoL10n.s(en: "The camera is starting…", zh: "摄像头正在启动…") }
    switch model.look {
    case .none: return PianoL10n.s(en: "Look at the tablet", zh: "请看向平板")
    case .tooSmall: return PianoL10n.s(en: "Come closer", zh: "请靠近一些")
    case .tooDark: return PianoL10n.s(en: "More light, please", zh: "光线太暗")
    case .turned: return PianoL10n.s(en: "Face the tablet", zh: "请正对平板")
    case .good: return PianoL10n.s(en: "Move your head a little", zh: "很好，请稍微转动头部")
    }
  }

  @ViewBuilder private var recording: some View {
    VStack(spacing: 12) {
      ZStack {
        Color.black.opacity(0.85)
        if let picture = model.picture {
          Image(decorative: picture, scale: 1).resizable().interpolation(.medium).aspectRatio(contentMode: .fill).scaleEffect(x: -1, y: 1)   // as a mirror
        } else {
          ProgressView().controlSize(.regular).tint(.white)
        }
      }
      .frame(width: 220, height: 220)
      .clipShape(Circle())
      .overlay(Circle().strokeBorder(model.look == .good ? Color.green : .secondary.opacity(0.4), lineWidth: 4))
      .accessibilityLabel(PianoL10n.s(en: "Camera preview", zh: "摄像头预览"))
      Text(hint).font(.title3.weight(.semibold)).accessibilityIdentifier("face.hint")
      HStack(spacing: 8) {
        ForEach(0..<PianoFaceModel.pictures, id: \.self) { i in
          Circle().fill(i < model.kept ? Color.green : .secondary.opacity(0.3)).frame(width: 10, height: 10)
        }
      }
      .accessibilityElement(children: .ignore)
      .accessibilityLabel(PianoL10n.s(en: "\(model.kept) of \(PianoFaceModel.pictures)", zh: "已完成 \(model.kept)/\(PianoFaceModel.pictures)"))
      Button(PianoL10n.s(en: "Cancel", zh: "取消")) { model.cancel() }.accessibilityIdentifier("face.cancel")
    }
    .frame(maxWidth: .infinity)
  }
}
