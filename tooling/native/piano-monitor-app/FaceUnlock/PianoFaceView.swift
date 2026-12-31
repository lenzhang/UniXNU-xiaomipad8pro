// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// 面容解锁: a row of the touch lock's page, and the page that takes its place for the password and the camera.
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
    box.field.font = .systemFont(ofSize: 18)
    box.field.isBordered = false
    box.field.drawsBackground = false
    box.field.focusRingType = .none
    box.field.placeholderString = PianoL10n.s(en: "Mac login password", zh: "Mac 登录密码")
    box.field.setAccessibilityIdentifier("face.password")
    DispatchQueue.main.async { [field = box.field] in field.window?.makeFirstResponder(field) }
    return box.field
  }
  func updateNSView(_ view: NSSecureTextField, context: Context) {}
}

struct PianoFaceUnlockView: View {
  let model: PianoFaceModel
  @State private var box = PianoFacePasswordField.Box()
  @State private var asksToDelete = false

  var body: some View {
    switch model.step {
    case .home: home
    case .password, .recording:
      VStack(alignment: .leading, spacing: 16) {
        if model.step == .password { password } else { recording }
        problem
      }
      .frame(maxWidth: .infinity, alignment: .leading)
    }
  }

  @ViewBuilder private var problem: some View {
    if let text = model.problem {
      Label(text, systemImage: "exclamationmark.triangle.fill").font(.system(size: 14)).foregroundStyle(.red)
        .fixedSize(horizontal: false, vertical: true).accessibilityIdentifier("face.problem")
    }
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
    let status = model.status
    PianoRowLabel(title: PianoL10n.s(en: "Face", zh: "面容"), note: state, minHeight: 72) {
      if status?.enrolled == true {
        PianoPill(id: "face.delete", title: PianoL10n.s(en: "Delete…", zh: "删除…"), destructive: true) { asksToDelete = true }
          .confirmationDialog(PianoL10n.s(en: "Delete your face from this tablet?", zh: "从这台平板删除你的面容数据？"), isPresented: $asksToDelete) {
            Button(PianoL10n.s(en: "Delete", zh: "删除"), role: .destructive) { Task { await model.delete() } }.accessibilityIdentifier("face.deleteConfirm")
          }
      }
      PianoPill(id: "face.record", title: status?.enrolled == true ? PianoL10n.s(en: "Again…", zh: "重新录入…") : PianoL10n.s(en: "Record…", zh: "录入…"),
                enabled: status?.secretSet == true) { model.start() }
    }
    .accessibilityElement(children: .contain)
    .accessibilityIdentifier("face.state")
    if model.recorded {
      Label(PianoL10n.s(en: "Your face is recorded. Only numbers were stored, no picture.", zh: "面容已录入。只保存了一组数字，没有保存照片。"), systemImage: "checkmark.circle.fill")
        .font(.system(size: 13)).foregroundStyle(.green).fixedSize(horizontal: false, vertical: true).padding(.horizontal, 16).padding(.bottom, 12)
        .frame(maxWidth: .infinity, alignment: .leading).accessibilityIdentifier("face.recorded")
    }
    if model.problem != nil { problem.padding(.horizontal, 16).padding(.bottom, 12).frame(maxWidth: .infinity, alignment: .leading) }
    if status?.secretSet == true || status?.enrolled == true {
      Text(Self.caution).font(.system(size: 13)).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
        .padding(.horizontal, 16).padding(.bottom, 12).frame(maxWidth: .infinity, alignment: .leading).accessibilityIdentifier("face.caution")
    }
  }

  static var caution: String {
    PianoL10n.s(en: "This is an ordinary camera: a photo of you can pass, so face unlock is less safe than a password.",
                zh: "这是普通摄像头：用你的照片也可能解锁，所以面容解锁不如密码安全。")
  }

  // MARK: The password, once

  @ViewBuilder private var password: some View {
    Text(PianoL10n.s(en: "Confirm with the Mac Password", zh: "用 Mac 登录密码确认")).font(.system(size: 20, weight: .semibold))
    Text(Self.caution).font(.system(size: 14)).fixedSize(horizontal: false, vertical: true)
    PianoFacePasswordField(box: box).pianoFieldBox()
      .onAppear { box.submit = { model.record(password: $0) } }
    HStack(spacing: 12) {
      PianoPill(id: "face.cancel", title: PianoL10n.s(en: "Cancel", zh: "取消")) { model.cancel() }
      PianoPill(id: "face.start", title: PianoL10n.s(en: "Start the Camera", zh: "打开摄像头"), primary: true) { box.send() }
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
      PianoPill(id: "face.stop", title: PianoL10n.s(en: "Cancel", zh: "取消")) { model.cancel() }
    }
    .frame(maxWidth: .infinity)
  }
}
