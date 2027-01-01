// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// 问题反馈: what happened, an optional recording of it, a look at what would be sent, and the button that sends it.
import AppKit
import SwiftUI

@MainActor @Observable
final class PianoFeedbackModel {
  enum Phase: Equatable {
    case editing, starting, collecting, sending, saving, sent
    case saved(URL, String)      // where the bundle is, and why it was not sent
    case failed(String)
  }
  private struct Form: Equatable {
    var category: PianoFeedbackCategory?
    var note: String
    var contact: String
    var recordedFrom: Date?
    var recordedTo: Date?
  }

  var category: PianoFeedbackCategory?
  var note = ""
  var contact = ""
  private(set) var recordedFrom: Date?
  private(set) var recordedTo: Date?
  private(set) var phase = Phase.editing
  private(set) var preview: PianoFeedbackBundle?

  @ObservationIgnored private let recorder: PianoLogRecorder
  @ObservationIgnored private let send: @Sendable (PianoFeedbackBundle) async -> PianoFeedbackError?
  @ObservationIgnored private let folders: [URL]
  @ObservationIgnored private var built: (form: Form, bundle: PianoFeedbackBundle)?

  init(recorder: PianoLogRecorder,
       send: @escaping @Sendable (PianoFeedbackBundle) async -> PianoFeedbackError? = { await PianoFeedbackClient().send($0) },
       folders: [URL] = [FileManager.default.homeDirectoryForCurrentUser.appendingPathComponent("Desktop", isDirectory: true),
                         PianoDiagSources().logs]) {
    self.recorder = recorder
    self.send = send
    self.folders = folders
  }

  var recording: Bool { recordedFrom != nil && recordedTo == nil }
  var busy: Bool { phase == .starting || phase == .collecting || phase == .sending || phase == .saving }
  var ready: Bool { category != nil && !recording && phase == .editing }
  private var form: Form { Form(category: category, note: note, contact: contact, recordedFrom: recordedFrom, recordedTo: recordedTo) }

  func startRecording() {
    guard phase == .editing, !recording else { return }
    phase = .starting
    recordedTo = nil
    recorder.startRepro { [weak self] in
      self?.recordedFrom = $0
      self?.phase = .editing
    }
  }

  func stopRecording() {
    guard recording else { return }
    recordedTo = Date()
    recorder.stopRepro()
  }

  func dropRecording() {
    recorder.cancelRepro()
    recordedFrom = nil
    recordedTo = nil
  }

  /// What was shown is what is sent: the bundle is made again only when the form has changed.
  private func bundle() async -> PianoFeedbackBundle? {
    guard ready, let category else { return nil }
    let form = form
    if let built, built.form == form { return built.bundle }
    phase = .collecting
    let made = await withCheckedContinuation { done in
      recorder.collect(category: category, note: note, contact: contact, until: recordedTo) { done.resume(returning: $0) }
    }
    built = (form, made)
    phase = .editing
    return made
  }

  func showPreview() async { preview = await bundle() }
  func hidePreview() { preview = nil }

  func submit() async {
    guard let bundle = await bundle() else { return }
    preview = nil
    phase = .sending
    guard let error = await send(bundle) else {
      reset()
      phase = .sent
      return
    }
    await save(bundle, because: error.text)
  }

  func saveToDesktop() async {
    guard let bundle = await bundle() else { return }
    preview = nil
    await save(bundle, because: "")
  }

  private func save(_ bundle: PianoFeedbackBundle, because reason: String) async {
    phase = .saving
    // Desktop may be cloud-backed, or closed to the app by Privacy & Security.
    let saved = await Task.detached(priority: .utility) { [folders, archive = bundle.archive] () -> URL? in
      let name = "piano-feedback-\(PianoLogRecorder.stamp(Date()))-\(UUID().uuidString.prefix(8)).tar.gz"
      for folder in folders {
        let url = folder.appendingPathComponent(name)
        if (try? archive.write(to: url, options: .atomic)) != nil { return url }
      }
      return nil
    }.value
    if let saved {
      phase = .saved(saved, reason)
    } else {
      let failure = PianoL10n.s(en: "The bundle could not be saved", zh: "诊断包没有保存成功")
      phase = .failed(reason.isEmpty ? failure : reason + "\n" + failure)
    }
  }

  /// Back to the form with what was typed; after a report was sent, an empty one.
  func edit() { if !busy { phase = .editing } }

  private func reset() {
    dropRecording()
    category = nil
    note = ""
    contact = ""
    built = nil
  }
}

struct PianoFeedbackView: View {
  @Bindable var model: PianoFeedbackModel
  let close: () -> Void

  var body: some View {
    Group {
      switch model.phase {
      case .sent: result("checkmark.circle.fill", .green, PianoL10n.s(en: "✓ Feedback sent. Thank you for helping!", zh: "✓ 反馈已提交，感谢帮助改进！"),
                         PianoL10n.s(en: "QQ group (in Chinese): ", zh: "QQ 交流群：") + PianoCommunityGroup.known().number, nil)
      case .saved(let url, let reason):
        result("folder.fill", .orange, PianoL10n.s(en: "Saved in \(url.deletingLastPathComponent().lastPathComponent): \(url.lastPathComponent)", zh: "诊断包已保存至 \(url.deletingLastPathComponent().lastPathComponent)：\(url.lastPathComponent)"), reason, url)
      case .failed(let reason): result("exclamationmark.triangle.fill", .red, reason, "", nil)
      default: if let preview = model.preview { previewPane(preview) } else { form }
      }
    }
    .padding(24)
    .frame(width: 520)
    .fixedSize(horizontal: false, vertical: true)
  }

  private var form: some View {
    VStack(alignment: .leading, spacing: 16) {
      LazyVGrid(columns: [GridItem(.flexible()), GridItem(.flexible())], spacing: 8) {
        ForEach(PianoFeedbackCategory.allCases) { item in
          Button { model.category = item } label: {
            Text(item.title).font(.system(size: 13, weight: model.category == item ? .semibold : .regular))
              .frame(maxWidth: .infinity, minHeight: 38)
              .background(model.category == item ? Color.accentColor.opacity(0.22) : Color.primary.opacity(0.06), in: RoundedRectangle(cornerRadius: 9))
              .overlay(RoundedRectangle(cornerRadius: 9).stroke(model.category == item ? Color.accentColor : .clear, lineWidth: 1.5))
              .contentShape(Rectangle())
          }
          .buttonStyle(.plain)
          .accessibilityAddTraits(model.category == item ? .isSelected : [])
          .accessibilityIdentifier("feedback.category.\(item.rawValue)")
        }
      }
      TextField(PianoL10n.s(en: "What happened? One sentence is enough", zh: "发生了什么？一句话就够"), text: $model.note, axis: .vertical).lineLimit(2...5)
        .accessibilityIdentifier("feedback.note")
      TextField(PianoL10n.s(en: "Nickname, so we can reach you (optional)", zh: "联系昵称（选填，方便我们找到你）"), text: $model.contact)
        .accessibilityIdentifier("feedback.contact")
      recordingRow
      Text(PianoL10n.s(
        en: "Sent only when you press Send. Serial numbers, network names, addresses and user names are removed first, and nothing you type on a keyboard is included. Bundles are deleted after 30 days.",
        zh: "只有点「提交反馈」才会上传。上传前会去掉序列号、网络名称、地址和用户名，不含任何键盘输入。诊断包 30 天后删除。"))
        .font(.callout).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
      HStack {
        Button(PianoL10n.s(en: "Preview", zh: "预览脱敏摘要")) { Task { await model.showPreview() } }.disabled(!model.ready).accessibilityIdentifier("feedback.preview")
        Button(PianoL10n.s(en: "Save to Desktop", zh: "存到桌面")) { Task { await model.saveToDesktop() } }.disabled(!model.ready).accessibilityIdentifier("feedback.save")
        Spacer()
        if model.busy { ProgressView().controlSize(.small) }
        sendButton
      }
    }
    .textFieldStyle(.roundedBorder)
    .controlSize(.large)
    .disabled(model.busy)
  }

  private var sendButton: some View {
    Button(model.phase == .collecting ? PianoL10n.s(en: "Collecting…", zh: "正在整理…")
      : model.phase == .sending ? PianoL10n.s(en: "Sending…", zh: "正在提交…") : PianoL10n.s(en: "Send Feedback", zh: "提交反馈")) { Task { await model.submit() } }
      .buttonStyle(.borderedProminent).disabled(!model.ready).accessibilityIdentifier("feedback.send")
  }

  @ViewBuilder private var recordingRow: some View {
    HStack(spacing: 10) {
      if model.recording, let start = model.recordedFrom {
        Image(systemName: "record.circle").foregroundStyle(.red)
        Text("\(PianoL10n.s(en: "Recording: make the problem happen now", zh: "正在录制，请现在重现问题"))  \(Text(start, style: .timer).monospacedDigit())")
        Spacer()
        Button(PianoL10n.s(en: "Stop", zh: "结束录制")) { model.stopRecording() }.accessibilityIdentifier("feedback.recordStop")
      } else if let start = model.recordedFrom, let end = model.recordedTo {
        Image(systemName: "checkmark.circle").foregroundStyle(.green)
        Text(PianoL10n.s(en: "Recorded \(max(1, Int(end.timeIntervalSince(start)))) s", zh: "已录制 \(max(1, Int(end.timeIntervalSince(start)))) 秒"))
        Spacer()
        Button(PianoL10n.s(en: "Discard", zh: "不用这段")) { model.dropRecording() }.accessibilityIdentifier("feedback.recordDrop")
      } else {
        Text(PianoL10n.s(en: "Can you make it happen again? Record it.", zh: "能重现吗？录下这段时间的日志更容易找到原因"))
          .foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
        Spacer()
        Button(PianoL10n.s(en: "Start Recording", zh: "开始复现录制")) { model.startRecording() }.accessibilityIdentifier("feedback.record")
      }
    }
    .padding(12)
    .background(Color.primary.opacity(0.05), in: RoundedRectangle(cornerRadius: 10))
  }

  private func previewPane(_ bundle: PianoFeedbackBundle) -> some View {
    VStack(alignment: .leading, spacing: 14) {
      ScrollView {
        Text(bundle.summary + "\n" + bundle.files.map { "\($0.name)  \(ByteCountFormatter.string(fromByteCount: Int64($0.bytes), countStyle: .file))" }.joined(separator: "\n"))
          .font(.system(size: 12, design: .monospaced)).textSelection(.enabled).frame(maxWidth: .infinity, alignment: .leading)
      }
      .frame(height: 380)
      HStack {
        Button(PianoL10n.s(en: "Back", zh: "返回")) { model.hidePreview() }.accessibilityIdentifier("feedback.previewBack")
        Text(PianoL10n.s(en: "Upload size: ", zh: "上传大小：") + ByteCountFormatter.string(fromByteCount: Int64(bundle.archive.count), countStyle: .file))
          .font(.callout).foregroundStyle(.secondary)
        Spacer()
        sendButton
      }
    }
    .controlSize(.large)
  }

  private func result(_ symbol: String, _ color: Color, _ title: String, _ detail: String, _ file: URL?) -> some View {
    VStack(spacing: 14) {
      Image(systemName: symbol).font(.system(size: 44)).foregroundStyle(color)
      Text(title).font(.title3.weight(.semibold)).multilineTextAlignment(.center)
      if !detail.isEmpty { Text(detail).foregroundStyle(.secondary) }
      HStack {
        if let file { Button(PianoL10n.s(en: "Show in Finder", zh: "在访达中显示")) { NSWorkspace.shared.activateFileViewerSelecting([file]) }.accessibilityIdentifier("feedback.show") }
        if model.phase != .sent { Button(PianoL10n.s(en: "Back", zh: "返回")) { model.edit() }.accessibilityIdentifier("feedback.back") }
        Button(PianoL10n.s(en: "Done", zh: "完成")) { model.edit(); close() }.buttonStyle(.borderedProminent).accessibilityIdentifier("feedback.done")
      }
      .padding(.top, 6)
    }
    .controlSize(.large)
    .frame(maxWidth: .infinity, minHeight: 260)
  }
}

/// One window. Closing it keeps the form and a running recording.
@MainActor
final class PianoFeedbackWindow {
  let model: PianoFeedbackModel
  private var window: NSWindow?

  init(recorder: PianoLogRecorder) { model = PianoFeedbackModel(recorder: recorder) }

  func present() {
    if window == nil {
      let host = NSHostingController(rootView: PianoFeedbackView(model: model) { [weak self] in self?.window?.close() })
      let made = NSWindow(contentViewController: host)
      made.title = PianoL10n.s(en: "Report a Problem", zh: "问题反馈")
      made.styleMask = [.titled, .closable, .miniaturizable]
      made.setAccessibilityIdentifier("feedback.window")
      made.isReleasedWhenClosed = false
      made.center()
      window = made
    }
    NSApp.activate(ignoringOtherApps: true)
    window?.pianoComeToFront()
  }
}
