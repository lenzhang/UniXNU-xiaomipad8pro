// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The panel under the menu bar item: battery and warmth, six tiles for a finger, and the way to everything else.
// The popover is the one layer of glass; what lies on it is a plain fill, so that the panel costs little while the tablet works.
import SwiftUI

extension PianoOskLayoutMode {
  var plainTitle: String {
    switch self {
    case .docked: PianoL10n.s(en: "At the bottom", zh: "停靠底部")
    case .split: PianoL10n.s(en: "Two halves", zh: "左右分开")
    case .floating: PianoL10n.s(en: "Small, floating", zh: "悬浮小键盘")
    }
  }
  var plainNote: String {
    switch self {
    case .docked: PianoL10n.s(en: "As wide as the screen, the largest keys", zh: "和屏幕一样宽，按键最大")
    case .split: PianoL10n.s(en: "For two thumbs", zh: "两只手拿着，用拇指打字")
    case .floating: PianoL10n.s(en: "Drag it where you like", zh: "可以拖到任何位置")
    }
  }
}

/// When the on-screen keyboard comes up, on the panel's page and in the settings window.
struct PianoOskWhenRows: View {
  let id: String
  @ObservedObject var store: PianoControlCenterStore

  var body: some View {
    PianoChoiceRow(id: "\(id).auto", title: PianoL10n.s(en: "Comes up by itself", zh: "自动弹出"),
                   note: PianoL10n.s(en: "When you tap a text field", zh: "点输入框时出现"), chosen: !store.oskByHand) { store.selectOskByHand(false) }
    PianoLine()
    PianoChoiceRow(id: "\(id).byHand", title: PianoL10n.s(en: "Only from the keyboard icon in the menu bar", zh: "点顶栏键盘图标才弹出"),
                   note: PianoL10n.s(en: "Tap it again to put the keyboard away", zh: "再点一下收起"), chosen: store.oskByHand) { store.selectOskByHand(true) }
  }
}

extension PianoRefreshPreset {
  var plainNote: String {
    switch self {
    case .power60: PianoL10n.s(en: "Uses the least power", zh: "最省电")
    case .smooth90: PianoL10n.s(en: "Smoother, little more power", zh: "更顺一些，耗电不多")
    case .balanced120: PianoL10n.s(en: "For every day", zh: "日常使用")
    case .max144: PianoL10n.s(en: "Smoothest, uses more power", zh: "最流畅，更耗电")
    }
  }
}

struct PianoPanelView: View {
  static let size = CGSize(width: 460, height: 504)
  @ObservedObject var store: PianoControlCenterStore

  var body: some View {
    ViewThatFits(in: .vertical) {
      content
      ScrollView { content }.scrollIndicators(.visible)   // a display scaled so far up that the panel does not fit
    }
    .frame(width: Self.size.width)
    .frame(maxHeight: max(240, store.panelRoom))
    .fixedSize(horizontal: true, vertical: false)
  }

  private var content: some View {
    VStack(spacing: 12) {
      header
      switch store.panelPage {
      case .tiles: tiles
      case .keyboard: choices(PianoL10n.s(en: "On-Screen Keyboard", zh: "屏幕键盘")) {
        ForEach(PianoOskLayoutMode.allCases) { m in
          if m != .docked { PianoLine() }
          PianoChoiceRow(id: "osk.\(m.rawValue)", title: m.plainTitle, note: m.plainNote, chosen: store.oskMode == m) {
            store.selectOskMode(m)
            store.panelPage = .tiles
          }
        }
      }
      VStack(spacing: 0) { PianoOskWhenRows(id: "osk.when", store: store) }.pianoCard()
      case .rate: choices(PianoL10n.s(en: "Refresh Rate", zh: "刷新率")) {
        ForEach(store.refreshPresets) { p in
          if p != store.refreshPresets.first { PianoLine() }
          PianoChoiceRow(id: "rate.\(p.rawValue)", title: "\(p.rawValue) Hz", note: p.plainNote, chosen: store.refreshPreset == p) {
            store.selectRefreshPreset(p)
            store.panelPage = .tiles
          }
        }
      }
      }
    }
    .padding(20)
    .frame(width: Self.size.width)
    .frame(minHeight: Self.size.height, alignment: .top)
  }

  // MARK: Battery and warmth

  private var header: some View {
    let r = store.reading, hot = r.heat != .normal
    return Button { store.openSettings(.energy) } label: {
      VStack(alignment: .leading, spacing: 8) {
        HStack(spacing: 0) {
          VStack(alignment: .leading, spacing: 1) {
            Text(r.percent.map { "\($0)%" } ?? "—").font(.system(size: 40, weight: .semibold, design: .rounded)).monospacedDigit()
            Text(r.supplyText).font(.system(size: 14)).foregroundStyle(.secondary).lineLimit(1).minimumScaleFactor(0.85)
          }
          Spacer(minLength: 8)
          VStack(alignment: .trailing, spacing: 1) {
            Text(r.skinC.map { String(format: "%.0f°C", $0) } ?? "—").font(.system(size: 28, weight: .semibold, design: .rounded)).monospacedDigit()
            Text(r.heatText).font(.system(size: 14, weight: hot ? .semibold : .regular)).lineLimit(1)
          }
          .foregroundStyle(hot ? AnyShapeStyle(PianoPanelColor.warning) : AnyShapeStyle(.primary)).layoutPriority(1)
          Image(systemName: "chevron.right").font(.system(size: 14, weight: .semibold)).foregroundStyle(.tertiary).padding(.leading, 14)
        }
        if let split = r.split {
          VStack(alignment: .leading, spacing: 3) {
            Text(split).monospacedDigit()
            if let sentence = r.limitSentence { Text(sentence) }
          }
          .font(.system(size: 13)).foregroundStyle(.secondary).multilineTextAlignment(.leading).lineLimit(3).fixedSize(horizontal: false, vertical: true)
        }
        if let sentence = r.heatSentence {
          Label(sentence, systemImage: "thermometer.high").font(.system(size: 14, weight: .medium)).foregroundStyle(PianoPanelColor.warning)
            .lineLimit(2).fixedSize(horizontal: false, vertical: true)
        }
      }
      .padding(.horizontal, 18).padding(.vertical, 10)
      .frame(maxWidth: .infinity, minHeight: 88)
      .pianoCard(tint: hot ? .orange : nil)
    }
    .buttonStyle(PianoPressStyle(radius: 22))
    .accessibilityIdentifier("panel.status")
  }

  // MARK: The tiles

  private var tiles: some View {
    VStack(spacing: 12) {
      HStack(spacing: 12) {
        PianoTile(id: "tile.touchMode", symbol: "rectangle.and.hand.point.up.left.filled", title: PianoL10n.s(en: "Trackpad Mode", zh: "触控板模式"),
                  state: touchState, problem: store.touchProblem != nil, on: store.touchMode == .trackpad) {
          store.selectTouchMode(store.touchMode.toggled)
        }
        PianoTile(id: "tile.autoRotate", symbol: store.autoRotateOn ? "rotate.right" : "lock.rotation", title: PianoL10n.s(en: "Auto-Rotate", zh: "自动旋转"),
                  state: store.autoRotateOn ? PianoL10n.s(en: "On", zh: "已打开") : PianoL10n.s(en: "Picture stays", zh: "画面方向已锁定"), on: store.autoRotateOn) {
          store.toggleAutoRotate()
        }
      }
      HStack(spacing: 12) {
        PianoTile(id: "tile.keyboard", symbol: "keyboard", title: PianoL10n.s(en: "Keyboard", zh: "屏幕键盘"), state: store.oskMode.plainTitle, more: true) {
          store.panelPage = .keyboard
        }
        PianoTile(id: "tile.rate", symbol: "gauge.with.dots.needle.67percent", title: PianoL10n.s(en: "Refresh Rate", zh: "刷新率"),
                  state: rateState, problem: store.refreshProblem != nil, more: true) {
          store.panelPage = .rate
        }
      }
      HStack(spacing: 12) {
        PianoTile(id: "tile.keepAwake", symbol: store.keepAwakeOn ? "cup.and.saucer.fill" : "cup.and.saucer", title: PianoL10n.s(en: "Keep Display On", zh: "保持亮屏"),
                  state: store.keepAwakeOn ? PianoL10n.s(en: "Never turns off by itself", zh: "屏幕不会自己关") : PianoL10n.s(en: "Off", zh: "已关闭"), on: store.keepAwakeOn) {
          store.toggleKeepAwake()
        }
        torch
      }
      ways
    }
  }

  private var touchState: String {
    if let problem = store.touchProblem { return problem }
    guard store.touchMode == .trackpad else { return PianoL10n.s(en: "Finger taps directly", zh: "手指直接点") }
    return store.sayWayBack
      ? PianoL10n.s(en: "Double-tap with four fingers to switch back", zh: "四指连点两下屏幕可以切换回来")
      : PianoL10n.s(en: "Finger moves the pointer", zh: "手指移动指针")
  }

  private var rateState: String {
    if store.refreshWish != nil { return PianoL10n.s(en: "Changing…", zh: "正在切换…") }
    if let problem = store.refreshProblem { return problem }
    let now = String(format: "%.0f Hz", store.measuredRefreshHz)
    switch store.rateLowered {
    case .pen: return PianoL10n.s(en: "\(now) while the pen is in use", zh: "用触控笔时为 \(now)")
    case .size: return PianoL10n.s(en: "\(now) at this display size", zh: "当前显示大小下为 \(now)")
    case .saver: return PianoL10n.s(en: "\(now) in Low Power Mode", zh: "低电量模式下为 \(now)")
    case nil: return now
    }
  }

  private var torch: some View {
    let on = store.torchAvailable && store.torchLevelMa > 0
    return HStack(spacing: 0) {
      Button { store.toggleTorch() } label: {
        PianoTileLabel(symbol: on ? "flashlight.on.fill" : "flashlight.off.fill", title: PianoL10n.s(en: "Flashlight", zh: "手电筒"),
                       state: store.torchProblem ?? (!store.torchAvailable ? PianoL10n.s(en: "Not available", zh: "现在用不了") : on ? PianoL10n.s(en: "On", zh: "已打开") : PianoL10n.s(en: "Off", zh: "已关闭")), problem: store.torchProblem != nil, on: on)
      }
      .buttonStyle(PianoPressStyle(radius: 22))
      .accessibilityIdentifier("tile.torch")
      if on {
        Button { store.openSettings(.display, at: "torch") } label: {
          Image(systemName: "slider.horizontal.3").font(.system(size: 17, weight: .semibold)).foregroundStyle(.secondary)
            .frame(width: 48, height: 88).contentShape(Rectangle())
        }
        .buttonStyle(PianoPressStyle(radius: 22))
        .accessibilityLabel(PianoL10n.s(en: "Flashlight brightness", zh: "手电筒亮度"))
        .accessibilityIdentifier("tile.torchLevels")
      }
    }
    .pianoCard(on: on).opacity(store.torchAvailable || store.torchProblem != nil ? 1 : 0.5)
  }

  /// The last row: everything else, and the way to tell us that something is wrong.
  private var ways: some View {
    HStack(spacing: 12) {
      way("panel.settings", "gearshape.fill", PianoL10n.s(en: "All Settings", zh: "所有设置"),
          store.newVersion.map { PianoL10n.s(en: "New version \($0)", zh: "有新版本 \($0)") } ?? PianoL10n.s(en: "Display, touch, battery…", zh: "显示、触控、电池…"),
          new: store.newVersion != nil) { store.openSettings(store.newVersion == nil ? nil : .update) }
      way("panel.feedback", "exclamationmark.bubble.fill", PianoL10n.s(en: "Report a Problem", zh: "反馈问题"),
          PianoL10n.s(en: "Tell us what went wrong", zh: "哪里不对，告诉我们")) { store.openFeedback() }
    }
  }

  private func way(_ id: String, _ symbol: String, _ title: String, _ note: String, new: Bool = false, act: @escaping () -> Void) -> some View {
    Button(action: act) {
      HStack(spacing: 11) {
        Image(systemName: symbol).font(.system(size: 19)).frame(width: 26)
          .overlay(alignment: .topTrailing) { if new { Circle().fill(.red).frame(width: 10, height: 10).offset(x: 4, y: -3) } }
        VStack(alignment: .leading, spacing: 1) {
          Text(title).font(.system(size: 16.5, weight: .semibold)).lineLimit(1).minimumScaleFactor(0.8)
          Text(note).font(.system(size: 14, weight: new ? .medium : .regular)).foregroundStyle(new ? AnyShapeStyle(.primary) : AnyShapeStyle(.secondary))
            .lineLimit(1).minimumScaleFactor(0.8)
        }
        Spacer(minLength: 0)
      }
      .padding(.horizontal, 16).frame(maxWidth: .infinity, minHeight: 64).pianoCard()
    }
    .buttonStyle(PianoPressStyle(radius: 22))
    .accessibilityIdentifier(id)
  }

  // MARK: The choices of one tile

  private func choices(_ title: String, @ViewBuilder rows: () -> some View) -> some View {
    VStack(spacing: 12) {
      Button { store.panelPage = .tiles } label: {
        HStack(spacing: 12) {
          Image(systemName: "chevron.left").font(.system(size: 17, weight: .semibold))
          Text(title).font(.system(size: 17, weight: .semibold))
          Spacer()
        }
        .padding(.horizontal, 18).frame(maxWidth: .infinity, minHeight: 48).contentShape(Rectangle())
      }
      .buttonStyle(PianoPressStyle(radius: 22))
      .accessibilityLabel(PianoL10n.s(en: "Back", zh: "返回"))
      .accessibilityIdentifier("panel.back")
      VStack(spacing: 0) { rows() }.pianoCard()
    }
  }
}

enum PianoPanelColor {
  /// Orange that can be read as text on a light and on a dark ground.
  static let warning = Color(nsColor: NSColor(name: nil) { look in
    look.bestMatch(from: [.aqua, .darkAqua]) == .darkAqua ? NSColor(red: 1, green: 0.66, blue: 0.27, alpha: 1) : NSColor(red: 0.70, green: 0.30, blue: 0, alpha: 1)
  })
}

private struct PianoCard: ViewModifier {
  let on: Bool
  let tint: Color?
  @Environment(\.colorScheme) private var scheme
  @Environment(\.colorSchemeContrast) private var contrast

  func body(content: Content) -> some View {
    let shape = RoundedRectangle(cornerRadius: 22, style: .continuous)
    let fill = scheme == .dark ? Color.white.opacity(on ? 0.22 : 0.10) : Color.white.opacity(on ? 0.95 : 0.62)
    content
      .background { shape.fill(fill); if let tint { shape.fill(tint.opacity(0.22)) } }
      .overlay { shape.strokeBorder(Color.primary.opacity(contrast == .increased ? 0.6 : 0.06), lineWidth: 1).allowsHitTesting(false) }
      .contentShape(shape)
  }
}

extension View {
  func pianoCard(on: Bool = false, tint: Color? = nil) -> some View { modifier(PianoCard(on: on, tint: tint)) }
}

struct PianoTileLabel: View {
  let symbol: String
  let title: String
  let state: String
  var problem = false
  var on = false
  var more = false

  var body: some View {
    HStack(spacing: 11) {
      Image(systemName: symbol).font(.system(size: 20, weight: .semibold)).foregroundStyle(on ? Color.white : .primary.opacity(0.8))
        .frame(width: 46, height: 46).background(on ? Color.accentColor : Color.primary.opacity(0.09), in: Circle())
      VStack(alignment: .leading, spacing: 3) {
        Text(title).font(.system(size: 16.5, weight: .semibold)).lineLimit(1).minimumScaleFactor(0.8)
        Text(state).font(.system(size: 14)).foregroundStyle(problem ? AnyShapeStyle(PianoPanelColor.warning) : AnyShapeStyle(.secondary))
          .lineLimit(3).minimumScaleFactor(0.85).fixedSize(horizontal: false, vertical: true)
      }
      Spacer(minLength: 0)
      if more { Image(systemName: "chevron.right").font(.system(size: 13, weight: .semibold)).foregroundStyle(.tertiary) }
    }
    .multilineTextAlignment(.leading)
    .padding(.horizontal, 12).frame(maxWidth: .infinity).frame(height: 88)
    .contentShape(Rectangle())
  }
}

private struct PianoTile: View {
  let id: String
  let symbol: String
  let title: String
  let state: String
  var problem = false
  var on = false
  var more = false
  let act: () -> Void

  var body: some View {
    Button(action: act) { PianoTileLabel(symbol: symbol, title: title, state: state, problem: problem, on: on, more: more).pianoCard(on: on) }
      .buttonStyle(PianoPressStyle(radius: 22))
      .accessibilityIdentifier(id)
      .accessibilityAddTraits(on ? .isSelected : [])
  }
}
