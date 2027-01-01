// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// 所有设置: one window with a list of pages at its left. What a user touches daily is in the panel (PianoPanelView.swift).
import AppKit
import Observation
import SwiftUI

enum PianoSettingsSection: String, CaseIterable, Identifiable {
  case display, touch, lock, energy, cover, bar, boot, update, help   // as in the list: what is used most comes first
  var id: String { rawValue }
  /// A gap stands before it in the list: daily use, the rare things, the app itself.
  var startsPart: Bool { self == .bar || self == .update }

  var title: String {
    switch self {
    case .lock: PianoL10n.s(en: "Touch Lock", zh: "触控锁屏")
    case .touch: PianoL10n.s(en: "Touch & Keyboard", zh: "触控与键盘")
    case .display: PianoL10n.s(en: "Display & Flashlight", zh: "显示与手电筒")
    case .energy: PianoL10n.s(en: "Battery & Speed", zh: "电池与性能")
    case .cover: PianoL10n.s(en: "Cover & Power Key", zh: "合盖与电源键")
    case .boot: PianoL10n.s(en: "Start a System", zh: "启动系统")
    case .update: PianoL10n.s(en: "Updates", zh: "更新")
    case .help: PianoL10n.s(en: "Help & About", zh: "帮助与关于")
    case .bar: PianoL10n.s(en: "Menu Bar", zh: "菜单栏")
    }
  }
  var symbol: String {
    switch self {
    case .lock: "lock.shield.fill"
    case .touch: "keyboard.fill"
    case .display: "sun.max.fill"
    case .energy: "battery.75percent"
    case .cover: "power"
    case .boot: "arrow.triangle.2.circlepath"
    case .update: "arrow.down.circle.fill"
    case .help: "questionmark.circle.fill"
    case .bar: "menubar.rectangle"
    }
  }
  var tint: Color {
    switch self {
    case .lock: .green
    case .touch, .bar: .gray
    case .display: .orange
    case .energy: .blue
    case .cover: .pink
    case .boot: .indigo
    case .update: .teal
    case .help: .purple
    }
  }
}

/// What the window's pages show beside the store's values.
@MainActor @Observable
final class PianoSettingsModel {
  var section = PianoSettingsSection.display {
    didSet {
      guard section != oldValue else { return }
      if oldValue == .lock { leaveLock() }
      onLook()
    }
  }
  /// The window can be seen: a covered or closed one costs no sample.
  var seen = false { didSet { if seen != oldValue { onLook() } } }
  private(set) var hostRevision = 0   // the host's values are not observable: a page reads them again when this moves
  var copied: String?
  var target: String?   // the group a page is opened for, when it stands below the page's first rows

  @ObservationIgnored weak var host: PianoPanelHost?
  @ObservationIgnored let store: PianoControlCenterStore
  @ObservationIgnored let monitor: MonitorModel
  @ObservationIgnored let lock: PianoTouchLockModel
  @ObservationIgnored let face: PianoFaceModel
  @ObservationIgnored let pen: PianoPenModel
  @ObservationIgnored let community: PianoCommunityModel
  @ObservationIgnored var readPack: (PianoPack) -> PianoPackInfo = PianoPackInfo.read
  @ObservationIgnored var onLook: () -> Void = {}
  @ObservationIgnored var openGuide: () -> Void = {}
  @ObservationIgnored var openFeedback: () -> Void = {}
  @ObservationIgnored var copy: (String) -> Void = { text in
    NSPasteboard.general.clearContents()
    NSPasteboard.general.setString(text, forType: .string)
  }

  init(store: PianoControlCenterStore, monitor: MonitorModel, lock: PianoTouchLockModel? = nil, face: PianoFaceModel? = nil, pen: PianoPenModel? = nil,
       community: PianoCommunityModel? = nil) {
    (self.store, self.monitor, self.lock, self.face, self.pen) = (store, monitor, lock ?? PianoTouchLockModel(), face ?? PianoFaceModel(), pen ?? PianoPenModel())
    self.community = community ?? PianoCommunityModel()
  }

  func hostChanged() { hostRevision &+= 1 }
  func leaveLock() { lock.cancel(); face.cancel() }

  func open(_ next: PianoSettingsSection?, _ method: PianoTouchLockModel.Method? = nil, at group: String? = nil) {
    if let next { section = next }
    target = group
    if section == .lock { Task { await lock.open(method); await face.refresh() } }
  }

  func flag(_ flag: ErhaiFlag) -> Bool { _ = hostRevision; return host?.flag(on: flag) ?? false }
  func inBar(_ control: ErhaiControl) -> Bool { _ = hostRevision; return host?.control(inBar: control) ?? false }
  var refreshSeconds: Double { _ = hostRevision; return host?.refreshSeconds ?? 0 }
  var launchesAtLogin: Bool { _ = hostRevision; return host?.launchesAtLogin ?? false }
  var bootTargets: [ErhaiBootTarget] { _ = hostRevision; return host?.bootTargets.filter(\.button) ?? [] }
  var pendingBoot: String? { _ = hostRevision; return host?.bootState?.pending }
  func set(_ flag: ErhaiFlag, _ on: Bool) { host?.setFlag(flag, on: on); hostChanged() }
  func control(_ name: String) -> ErhaiControl? { _ = hostRevision; return host?.controls.first { $0.identifier == name } }

  func copy(_ text: String, as name: String) {
    copy(text)
    copied = name
    Task { [weak self] in
      try? await Task.sleep(for: .seconds(2))
      if self?.copied == name { self?.copied = nil }
    }
  }
}

struct PianoSettingsView: View {
  static let size = CGSize(width: 940, height: 640)
  static let sidebar: CGFloat = 232
  let model: PianoSettingsModel
  @ObservedObject var store: PianoControlCenterStore
  let close: () -> Void

  var body: some View {
    HStack(spacing: 0) {
      sidebar
      Rectangle().fill(Color.primary.opacity(0.10)).frame(width: 1)
      VStack(spacing: 0) {
        HStack {
          Text(model.section.title).font(.system(size: 20, weight: .semibold)).lineLimit(1).accessibilityAddTraits(.isHeader)
          Spacer()
          Button(action: close) {
            Image(systemName: "xmark").font(.system(size: 14, weight: .bold)).foregroundStyle(.secondary)
              .frame(width: 44, height: 44).background(Color.primary.opacity(0.07), in: Circle())
          }
          .buttonStyle(PianoPressStyle(radius: 22))
          .accessibilityLabel(PianoL10n.s(en: "Close", zh: "关闭"))
          .accessibilityIdentifier("settings.close")
        }
        .padding(.leading, 40).padding(.trailing, 16).frame(height: 64)
        page.frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .top)
      }
      .background(Color(nsColor: .windowBackgroundColor))
    }
    .background(Color(nsColor: .windowBackgroundColor))
    .ignoresSafeArea()
  }

  private var sidebar: some View {
    VStack(spacing: 0) {
      Color.clear.frame(height: 48)   // the window's own buttons
      ScrollViewReader { list in
        ScrollView {   // on the smallest display the list is longer than the window
          VStack(spacing: 2) {
            ForEach(PianoSettingsSection.allCases) { s in tab(s).padding(.top, s.startsPart ? 10 : 0) }
          }
          .padding(.horizontal, 12)
        }
        .scrollBounceBehavior(.basedOnSize)
        .onChange(of: model.section, initial: true) { list.scrollTo(model.section.id) }
      }
      sign.padding(.horizontal, 12).padding(.vertical, 8)
    }
    .frame(width: Self.sidebar)
    .background(Color(nsColor: .underPageBackgroundColor))
  }

  private func tab(_ s: PianoSettingsSection) -> some View {
    let chosen = model.section == s
    return Button { model.open(s) } label: {
      HStack(spacing: 10) {
        Image(systemName: s.symbol).font(.system(size: 14, weight: .semibold)).foregroundStyle(.white)
          .frame(width: 28, height: 28).background(s.tint, in: RoundedRectangle(cornerRadius: 7, style: .continuous))
        Text(s.title).font(.system(size: 15)).foregroundStyle(chosen ? .white : .primary).lineLimit(1).minimumScaleFactor(0.8)
        Spacer(minLength: 0)
        if s == .update, store.newVersion != nil { Circle().fill(.red).frame(width: 10, height: 10) }
      }
      .padding(.horizontal, 10).frame(maxWidth: .infinity, minHeight: 48)
      .background(chosen ? Color.accentColor : .clear, in: RoundedRectangle(cornerRadius: 10, style: .continuous))
      .contentShape(Rectangle())
    }
    .buttonStyle(PianoPressStyle(radius: 10))
    .accessibilityAddTraits(chosen ? .isSelected : [])
    .accessibilityIdentifier("settings.tab.\(s.rawValue)")
  }

  /// Who makes this, and which version it is. It leads to the codes: the author's and the group's.
  private var sign: some View {
    let version = model.host.map { " · " + $0.info.systemVersion } ?? ""
    let name = "爸爸的魔法工坊", author = "lenzhang"
    return Button { model.open(.help, at: "author") } label: {
      HStack(spacing: 10) {
        PianoPicture(name: "xiaohongshu-avatar").frame(width: 36, height: 36).clipShape(Circle())
        VStack(alignment: .leading, spacing: 2) {
          Text(PianoL10n.s(en: author, zh: name)).font(.system(size: 14, weight: .medium)).lineLimit(1)
          Text(PianoL10n.s(en: name, zh: author) + version).font(.system(size: 12)).foregroundStyle(.secondary).lineLimit(2).minimumScaleFactor(0.85)
        }
        .multilineTextAlignment(.leading)
        Spacer(minLength: 0)
      }
      .padding(.horizontal, 8).frame(maxWidth: .infinity, minHeight: 52).contentShape(Rectangle())
    }
    .buttonStyle(PianoPressStyle(radius: 10))
    .accessibilityIdentifier("settings.author")
  }

  @ViewBuilder private var page: some View {
    if model.section == .lock, model.lock.step != .home || model.face.step != .home {
      PianoTouchLockView(model: model.lock, face: model.face).padding(.horizontal, 24).padding(.bottom, 20)   // a pattern is drawn here: nothing may scroll
    } else {
      ScrollViewReader { rows in
        ScrollView {
          VStack(alignment: .leading, spacing: 20) {
            switch model.section {
            case .display: PianoDisplayPage(model: model, store: store)
            case .touch: PianoTouchPage(model: model, store: store)
            case .lock: PianoTouchLockView(model: model.lock, face: model.face)
            case .energy: PianoEnergyPage(model: model, store: store)
            case .cover: PianoCoverPage(store: store)
            case .bar: PianoBarPage(model: model)
            case .boot: PianoBootPage(model: model)
            case .update: PianoUpdatePage(model: model, store: store)
            case .help: PianoHelpPage(model: model)
            }
          }
          .frame(maxWidth: .infinity, alignment: .leading)
          .padding(.horizontal, 24).padding(.top, 4).padding(.bottom, 28)
        }
        .onChange(of: model.target, initial: true) {
          guard let target = model.target else { return }
          Task { rows.scrollTo(target, anchor: .bottom); model.target = nil }   // once the page has its rows
        }
      }
      .id(model.section)   // each page opens at its top
    }
  }
}

/// One window. Closing it forgets what was typed.
@MainActor
final class PianoSettingsWindow: NSObject, NSWindowDelegate {
  let model: PianoSettingsModel
  private(set) var window: NSWindow?

  init(model: PianoSettingsModel) { self.model = model }

  func present(_ section: PianoSettingsSection? = nil, _ method: PianoTouchLockModel.Method? = nil, at group: String? = nil) {
    let window = window ?? make()
    self.window = window
    if !window.isVisible { place(window) }
    model.open(section, method, at: group)
    model.seen = true
    window.pianoComeToFront()
  }

  func make() -> NSWindow {
    let size = PianoSettingsView.size
    let made = NSWindow(contentRect: NSRect(origin: .zero, size: size), styleMask: [.titled, .closable, .fullSizeContentView], backing: .buffered, defer: false)
    made.contentView = NSHostingView(rootView: PianoSettingsView(model: model, store: model.store) { [weak self] in self?.window?.close() })
    (made.contentView as? NSHostingView<PianoSettingsView>)?.sizingOptions = []
    made.title = PianoL10n.s(en: "Piano Monitor Settings", zh: "Piano Monitor 设置")
    made.titleVisibility = .hidden
    made.titlebarAppearsTransparent = true
    made.isReleasedWhenClosed = false
    made.isMovableByWindowBackground = false
    made.identifier = NSUserInterfaceItemIdentifier("settings.window")
    made.setAccessibilityIdentifier("settings.window")
    made.delegate = self
    return made
  }

  /// In the middle, high on the screen: the on-screen keyboard comes up from below for the password.
  private func place(_ window: NSWindow) {
    guard let area = (NSScreen.main ?? NSScreen.screens.first)?.visibleFrame else { return }
    window.setFrame(Self.frame(in: area), display: false)
  }

  static func frame(in area: NSRect) -> NSRect {
    let w = min(PianoSettingsView.size.width, area.width - 16), h = min(PianoSettingsView.size.height, area.height - 16)
    let top = min(24, area.height - h)
    return NSRect(x: (area.midX - w / 2).rounded(), y: area.maxY - top - h, width: w, height: h)
  }

  /// The tablet was turned, or its display scaled.
  func screenChanged() {
    if let window, window.isVisible { place(window) }
  }

  func windowDidChangeOcclusionState(_ notification: Notification) {
    guard let window else { return }
    model.seen = window.isVisible && window.occlusionState.contains(.visible)
  }

  func windowWillClose(_ notification: Notification) {
    model.leaveLock()
    model.seen = false
  }
}
