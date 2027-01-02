// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The pages of the settings window, but for the touch lock's (../TouchLock).
import AppKit
import SwiftUI

// MARK: - 触控与键盘

struct PianoTouchPage: View {
  let model: PianoSettingsModel
  @ObservedObject var store: PianoControlCenterStore

  var body: some View {
    PianoGroup(header: PianoL10n.s(en: "What a finger does", zh: "手指怎么操作"),
               footer: PianoL10n.s(en: "Double-tap the screen with four fingers to switch between the two at any time. While the screen is locked and after a restart, a finger always taps directly.", zh: "随时可以用四指连点两下屏幕，在两种方式之间切换。锁屏时和重启以后，都是手指直接点。")) {
      PianoChoiceRow(id: "settings.touch.direct", title: PianoL10n.s(en: "Finger taps directly", zh: "手指直接点"),
                     note: PianoL10n.s(en: "What you touch is clicked", zh: "碰到哪里就点哪里"), chosen: store.touchMode == .direct) { store.selectTouchMode(.direct) }
      PianoLine()
      PianoChoiceRow(id: "settings.touch.trackpad", title: PianoL10n.s(en: "Trackpad mode", zh: "触控板模式"),
                     note: PianoL10n.s(en: "The screen moves the pointer, as a trackpad does", zh: "整块屏幕当触控板用，手指移动指针"), chosen: store.touchMode == .trackpad) { store.selectTouchMode(.trackpad) }
    }
    if let problem = store.touchProblem { PianoNote(text: problem, symbol: "exclamationmark.triangle.fill", color: PianoPanelColor.warning) }
    PianoGroup(header: PianoL10n.s(en: "On-screen keyboard", zh: "屏幕键盘"),
               footer: PianoL10n.s(en: "In a full-screen app, where the menu bar is hidden, the small bar that comes with a text field has a keyboard button too. To type a password on the lock screen and when you log in, the keyboard is there either way.",
                                   zh: "全屏应用里看不到顶栏：点输入框后出现的小条上也有键盘键。锁屏和登录要输密码时，无论选哪个，键盘都会出现。")) {
      PianoOskWhenRows(id: "settings.osk.when", store: store)
    }
    PianoGroup(header: PianoL10n.s(en: "Shape of the keyboard", zh: "键盘的样子")) {
      ForEach(PianoOskLayoutMode.allCases) { m in
        if m != .docked { PianoLine() }
        PianoChoiceRow(id: "settings.osk.\(m.rawValue)", title: m.plainTitle, note: m.plainNote, chosen: store.oskMode == m) { store.selectOskMode(m) }
      }
    }
    PianoPenGroup(pen: model.pen)
    PianoGroup(header: PianoL10n.s(en: "Mouse and trackpad", zh: "鼠标和触控板")) {
      scroll("settings.reverseMouse", "reverse-mouse", PianoL10n.s(en: "Reverse the mouse wheel", zh: "鼠标滚轮反向"))
      PianoLine()
      scroll("settings.reverseTrackpad", "reverse-trackpad", PianoL10n.s(en: "Reverse trackpad scrolling", zh: "触控板滚动反向"))
      if ["reverse-mouse", "reverse-trackpad"].contains(where: { model.control($0)?.state == .needsAuthorization }) {
        PianoLine()
        PianoLinkRow(id: "settings.allowScroll", title: PianoL10n.s(en: "Allow it in System Settings…", zh: "去「系统设置」里允许…"),
                     note: PianoL10n.s(en: "Switch on Piano Monitor under Accessibility", zh: "在「辅助功能」里打开 Piano Monitor"), symbol: "arrow.up.forward") {
          model.host?.open(URL(string: "x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility")!)
        }
      }
    }
  }

  private func scroll(_ id: String, _ name: String, _ title: String) -> some View {
    let state = model.control(name)?.state ?? .off
    return PianoSwitchRow(id: id, title: title, note: state == .needsAuthorization ? PianoL10n.s(en: "No effect yet: macOS has not allowed it", zh: "还没有生效：macOS 还没有允许") : nil,
                          isOn: state != .off) { _ in
      model.control(name)?.toggle()
      model.hostChanged()
    }
  }
}

/// Above the rows that the power service keeps: why they are grey, or why the last change was not made.
struct PianoPowerServiceNote: View {
  @ObservedObject var store: PianoControlCenterStore

  var body: some View {
    if !store.powerSettingsAvailable {
      PianoNote(text: PianoL10n.s(en: "The power service does not answer: what is grey cannot be changed now. Restart the tablet and try again.", zh: "电源服务没有回应，灰色的设置现在改不了。请重启平板再试。"),
                symbol: "exclamationmark.triangle.fill", color: .red)
    } else if let error = store.powerSettingsError {
      PianoNote(text: PianoL10n.s(en: "The last change was not made: \(error)", zh: "上一次改动没有生效：\(error)"), symbol: "exclamationmark.triangle.fill", color: .red)
    }
  }
}

// MARK: - 显示与手电筒

struct PianoDisplayPage: View {
  let model: PianoSettingsModel
  @ObservedObject var store: PianoControlCenterStore

  var body: some View {
    PianoPowerServiceNote(store: store)
    PianoGroup {
      PianoSwitchRow(id: "tile.autoBrightness", title: PianoL10n.s(en: "Adjust the brightness by itself", zh: "自动调节亮度"),
                     note: PianoL10n.s(en: "Follows the light around you; you can still change it yourself", zh: "跟随环境光；仍可随时手动调亮或调暗"),
                     isOn: store.autoBrightnessOn, enabled: store.powerSettingsAvailable) { _ in store.toggleAutoBrightness() }
      PianoLine()
      PianoSwitchRow(id: "tile.autoRotate.row", title: PianoL10n.s(en: "Auto-rotate", zh: "自动旋转"),
                     note: PianoL10n.s(en: "The picture turns with the tablet", zh: "画面跟着平板转"), isOn: store.autoRotateOn) { _ in store.toggleAutoRotate() }
      PianoLine()
      PianoLinkRow(id: "panel.lockSettings", title: PianoL10n.s(en: "When the display turns off and locks…", zh: "多久后关屏和锁定…"),
                   note: PianoL10n.s(en: "Opens Lock Screen in System Settings", zh: "打开「系统设置」里的「锁屏」"), symbol: "arrow.up.forward") {
        model.host?.open(URL(string: "x-apple.systempreferences:com.apple.Lock-Screen-Settings.extension")!)
      }
    }
    PianoGroup(header: PianoL10n.s(en: "Refresh rate", zh: "刷新率")) {
      ForEach(store.refreshPresets) { p in
        if p != store.refreshPresets.first { PianoLine() }
        PianoChoiceRow(id: "settings.rate.\(p.rawValue)", title: "\(p.rawValue) Hz", note: p.plainNote, chosen: store.refreshPreset == p) { store.selectRefreshPreset(p) }
      }
    }
    switch store.rateLowered {
    case .pen:
      PianoNote(text: PianoL10n.s(en: "120 Hz while the pen is in use; 144 Hz comes back when it is put away", zh: "用触控笔时为 120 Hz，把笔收好后恢复 144 Hz"))
    case .size:
      let now = Int(store.measuredRefreshHz.rounded()), chosen = store.refreshPreset.rawValue
      PianoNote(text: PianoL10n.s(en: "\(now) Hz at this display size; \(chosen) Hz comes back with a size that has less space",
                                  zh: "当前显示大小下为 \(now) Hz，改选空间小一些的显示大小后恢复 \(chosen) Hz"))
    case .saver:
      let chosen = store.refreshPreset.rawValue
      PianoNote(text: PianoL10n.s(en: "60 Hz in Low Power Mode; \(chosen) Hz comes back when the mode is off", zh: "低电量模式下为 60 Hz，关掉后恢复 \(chosen) Hz"))
    case nil: EmptyView()
    }
    if let problem = store.refreshProblem { PianoNote(text: problem, symbol: "exclamationmark.triangle.fill", color: PianoPanelColor.warning) }
    PianoGroup(footer: PianoL10n.s(en: "Turning the Dynamic Island on or off counts from the next restart. With it, full-screen apps leave a black strip at the top.",
                                   zh: "灵动岛打开或关掉，都在下次重启后生效；打开时，全屏应用在屏幕顶部会留一条黑边。")) {
      PianoSwitchRow(id: "tile.smoothFirst", title: PianoL10n.s(en: "Smoothness first", zh: "流畅优先"),
                     note: PianoL10n.s(en: "Windows lose their see-through effect; moving them gets smoother", zh: "关掉窗口的透明效果，拖动和切换更流畅"), isOn: store.smoothFirstOn) { _ in store.toggleSmoothFirst() }
      PianoLine()
      PianoSwitchRow(id: "settings.island", title: PianoL10n.s(en: "Dynamic Island", zh: "灵动岛"),
                     note: PianoL10n.s(en: "Shows what is playing at the top of the screen; tap it for the controls", zh: "在屏幕顶部显示正在播放的内容，点一下就能控制"),
                     isOn: store.islandOn ?? store.islandShown, enabled: store.islandOn != nil && !store.islandBusy) { store.onSetIsland?($0) }
    }
    if let problem = store.islandProblem {
      PianoNote(text: problem, symbol: "exclamationmark.triangle.fill", color: PianoPanelColor.warning)
    } else if let on = store.islandOn, on != store.islandShown, !store.islandBusy {
      PianoNote(text: on ? PianoL10n.s(en: "The Dynamic Island comes with the next restart", zh: "已打开，重启平板后出现灵动岛")
                         : PianoL10n.s(en: "The Dynamic Island goes with the next restart", zh: "已关闭，重启平板后灵动岛消失"), symbol: "arrow.clockwise.circle")
    }
    PianoGroup(header: PianoL10n.s(en: "Flashlight brightness", zh: "手电筒打开时的亮度"),
               footer: PianoL10n.s(en: "A light that is on changes at once.", zh: "手电筒亮着时，选了就变。")) {
      PianoChoiceRow(id: "torch.100", title: PianoL10n.s(en: "Low", zh: "弱光"), chosen: store.torchChoiceMa == 100) { store.chooseTorchLevel(100) }
      PianoLine()
      PianoChoiceRow(id: "torch.200", title: PianoL10n.s(en: "Medium", zh: "中光"), chosen: store.torchChoiceMa == 200) { store.chooseTorchLevel(200) }
      PianoLine()
      PianoChoiceRow(id: "torch.400", title: PianoL10n.s(en: "High", zh: "强光"), note: PianoL10n.s(en: "Gets warm, uses more power", zh: "会发热，更耗电"), chosen: store.torchChoiceMa == 400) { store.chooseTorchLevel(400) }
    }
    .id("torch")
  }
}

// MARK: - 电池与性能

struct PianoEnergyPage: View {
  let model: PianoSettingsModel
  @ObservedObject var store: PianoControlCenterStore

  var body: some View {
    let r = store.reading
    PianoPowerServiceNote(store: store)
    if let sentence = r.heatSentence { PianoNote(text: sentence, symbol: "thermometer.high", color: PianoPanelColor.warning) }
    PianoGroup {
      PianoSwitchRow(id: "tile.chargeLimit", title: PianoL10n.s(en: "Stop charging at 80%", zh: "充到 80% 就停"),
                     note: PianoL10n.s(en: "Spares a battery that is on the charger for long; it starts again at 75%", zh: "长期接着充电器时保护电池；降到 75% 再继续充"),
                     isOn: store.chargeLimitOn, enabled: store.chargeLimitAvailable) { _ in store.toggleChargeLimit() }
      PianoLine()
      PianoSwitchRow(id: "tile.deepSleep", title: PianoL10n.s(en: "Sleep soon after the display goes off", zh: "关屏后自动深睡"),
                     note: PianoL10n.s(en: "On battery, after 10 seconds; not while sound plays or a download runs", zh: "用电池时，关屏 10 秒后睡眠；正在播放声音或下载时不睡"),
                     isOn: store.autoDeepSleepOn, enabled: store.powerSettingsAvailable) { _ in store.toggleAutoDeepSleep() }
    }
    PianoGroup(header: PianoL10n.s(en: "Power", zh: "用电"), footer: [r.limitSentence, r.supplyText].compactMap { $0 }.joined(separator: "\n")) { lines(r.power) }
    PianoGroup(header: PianoL10n.s(en: "Speed and warmth", zh: "速度和温度")) { lines(r.speed) }
    PianoGroup(header: PianoL10n.s(en: "The last 5 minutes", zh: "最近 5 分钟")) {
      VStack(spacing: 14) {
        let s = model.monitor.sample
        Row(title: PianoL10n.s(en: "CPU clock", zh: "CPU 频率"), value: s.clusters.compactMap(\.nowMhz).max().map { String(format: "%.2f GHz", $0 / 1000) } ?? "—",
            history: model.monitor.history, metric: \.cpuMhz)
        Row(title: PianoL10n.s(en: "GPU clock", zh: "GPU 频率"), value: s.gpu.have ? String(format: "%.0f MHz", s.gpu.mhz) : "—",
            history: model.monitor.history, metric: \.gpuMhz)
        Row(title: PianoL10n.s(en: "Whole tablet uses", zh: "整机用电"), value: s.battery.systemDetail, history: model.monitor.history, metric: \.watts)
      }
      .padding(16)
    }
    PianoGroup(header: PianoL10n.s(en: "Battery", zh: "电池")) { lines(r.battery) }
    PianoGroup {
      PianoLinkRow(id: "telemetry.copy", title: model.copied == "telemetry" ? PianoL10n.s(en: "Copied", zh: "已复制") : PianoL10n.s(en: "Copy these readings", zh: "复制这些数据"),
                   note: PianoL10n.s(en: "For a question or a report; without serial number, network name or address", zh: "提问或反馈时用；不含序列号、网络名称和地址"),
                   symbol: model.copied == "telemetry" ? "checkmark" : "doc.on.doc") { model.copy(diagnostics, as: "telemetry") }
    }
  }

  @ViewBuilder private func lines(_ lines: [PianoReading.Line]) -> some View {
    if lines.isEmpty { PianoValueRow(title: PianoL10n.s(en: "No reading", zh: "读不到数据"), value: "—") }
    ForEach(lines) { line in
      if line != lines.first { PianoLine() }
      PianoValueRow(title: line.title, value: line.value)
    }
  }

  private var diagnostics: String {
    let r = store.reading, info = model.host?.info
    var text = ["Device: Xiaomi Pad 8 Pro (piano)", "System: \(info?.macOSLabel ?? "-") · UniXNU \(info?.systemVersion ?? "-")", "Kernel: \(info?.kernelRelease ?? "-")",
                "Battery: \(r.percent.map { "\($0)%" } ?? "-") · \(r.supplyText) · \(r.heatText)"]
    if let sentence = r.limitSentence { text.append("Charge: \(sentence)") }
    text += (r.power + r.speed + r.battery).map { "\($0.title): \($0.value)" }
    let policy = model.monitor.sample.policy
    if !policy.isEmpty { text.append("Policy: \(policy)") }
    return PianoDiagnostics.redact(text.joined(separator: "\n"))
  }
}

struct Row: View {
  let title: String
  let value: String
  let history: [HistoryPoint]
  let metric: (HistoryPoint) -> Double?

  var body: some View {
    VStack(alignment: .leading, spacing: 5) {
      HStack {
        Text(title)
        Spacer()
        Text(value).foregroundStyle(.secondary).monospacedDigit()
      }
      .font(.system(size: 14))
      Sparkline(history: history, metric: metric).frame(height: 44).background(Color.primary.opacity(0.05), in: RoundedRectangle(cornerRadius: 8))
    }
  }
}

/* the 5-minute sparkline: a polyline over the history ring, autoscaled */
struct Sparkline: View {
  let history: [HistoryPoint]
  let metric: (HistoryPoint) -> Double?

  var body: some View {
    Canvas { ctx, size in
      guard history.count >= 2, let last = history.last else { return }
      let values = history.compactMap(metric)
      var lo = values.min() ?? 0, hi = values.max() ?? 1
      if hi - lo < 0.001 { lo -= 0.5; hi += 0.5 }
      let range = hi - lo
      let duration = MonitorModel.historyDuration
      let start = last.time - duration
      var path = Path()
      var newSegment = true
      for point in history {
        guard let value = metric(point) else { newSegment = true; continue }
        let x = size.width * CGFloat(start.duration(to: point.time) / duration)
        let y = size.height * (1 - CGFloat((value - lo) / range)) * 0.9 + size.height * 0.05
        let p = CGPoint(x: x, y: y)
        if newSegment { path.move(to: p); newSegment = false } else { path.addLine(to: p) }
      }
      ctx.stroke(path, with: .color(.accentColor), style: StrokeStyle(lineWidth: 1.6, lineJoin: .round))
    }
    .accessibilityHidden(true)
  }
}

// MARK: - 合盖与电源键

struct PianoCoverPage: View {
  @ObservedObject var store: PianoControlCenterStore

  var body: some View {
    let on = store.powerSettingsAvailable
    PianoPowerServiceNote(store: store)
    PianoGroup(header: PianoL10n.s(en: "Closing the keyboard cover on battery", zh: "用电池时合上键盘盖"),
               footer: PianoL10n.s(en: "On the charger it sleeps too, unless an external display is connected.", zh: "接着充电器时也会睡眠；连着外接显示器则继续工作。")) {
      PianoChoiceRow(id: "panel.lid.sleep", title: PianoL10n.s(en: "Sleep", zh: "睡眠"), note: PianoL10n.s(en: "Saves the most power", zh: "最省电"),
                     chosen: store.lidSleepOnBattery, enabled: on) { store.onSetLidSleep?(true) }
      PianoLine()
      PianoChoiceRow(id: "panel.lid.displayOff", title: PianoL10n.s(en: "Turn off the display only", zh: "只关屏幕"), note: PianoL10n.s(en: "Downloads and sound go on", zh: "下载和声音继续"),
                     chosen: !store.lidSleepOnBattery, enabled: on) { store.onSetLidSleep?(false) }
    }
    PianoGroup(header: PianoL10n.s(en: "A short press of the power key", zh: "短按电源键"),
               footer: PianoL10n.s(en: "Holding it for 1.5 seconds always shows the choice to shut down.", zh: "按住 1.5 秒总会出现关机选项。")) {
      PianoChoiceRow(id: "panel.key.displayOff", title: PianoL10n.s(en: "Turn off the display and lock", zh: "关屏并锁定"), chosen: store.powerKeyDisplayOff, enabled: on) { store.onSetPowerKeyDisplayOff?(true) }
      PianoLine()
      PianoChoiceRow(id: "panel.key.sleep", title: PianoL10n.s(en: "Sleep", zh: "睡眠"), chosen: !store.powerKeyDisplayOff, enabled: on) { store.onSetPowerKeyDisplayOff?(false) }
    }
  }
}

// MARK: - 启动系统

struct PianoBootPage: View {
  let model: PianoSettingsModel

  var body: some View {
    let targets = model.bootTargets
    if let pending = model.pendingBoot {
      PianoGroup {
        PianoRowLabel(title: PianoL10n.s(en: "The next start: \(pending)", zh: "下次开机进入 \(pending)")) {
          PianoPill(id: "panel.boot.cancelPending", title: PianoL10n.s(en: "Cancel", zh: "取消")) { model.host?.cancelPendingBoot(); model.hostChanged() }
        }
      }
    }
    if targets.isEmpty {
      PianoNote(text: PianoL10n.s(en: "The power service does not answer, so no system can be started from here now. Restart the tablet and try again.", zh: "电源服务没有回应，现在不能从这里启动其他系统。请重启平板再试。"),
                symbol: "exclamationmark.triangle.fill", color: .red)
    } else {
      PianoGroup(header: PianoL10n.s(en: "On this tablet", zh: "这台平板上有"),
                 footer: PianoL10n.s(en: "You are asked once more before the tablet restarts. Save your work first.", zh: "重启前会再问你一次。请先保存工作。")) {
        ForEach(targets, id: \.identifier) { t in
          if t.identifier != targets.first?.identifier { PianoLine() }
          PianoLinkRow(id: "panel.boot.\(t.identifier)", title: Self.title(t), note: Self.note(t)) { model.host?.ask(toBoot: t); model.hostChanged() }
        }
      }
      PianoNote(text: PianoL10n.s(
        en: "Back to macOS: restart the other system and choose macOS within 3 seconds in the start menu.",
        zh: "回到 macOS：在另一个系统里选「重启」，启动菜单停 3 秒时点 macOS。"), symbol: "arrow.uturn.backward.circle")
    }
  }

  static func title(_ t: ErhaiBootTarget) -> String {
    t.identifier == "macos" ? PianoL10n.s(en: "Restart macOS", zh: "重启 macOS") : PianoL10n.s(en: "Start \(t.label)", zh: "启动 \(t.label)")
  }
  static func note(_ t: ErhaiBootTarget) -> String {
    switch t.identifier {
    case "macos": PianoL10n.s(en: "Restarts now and comes back here", zh: "马上重启，再回到这里")
    case "fastboot": PianoL10n.s(en: "Only for working on it from a computer; to leave, run fastboot reboot there", zh: "只在用电脑刷机时需要；离开时在电脑上运行 fastboot reboot")
    default: PianoL10n.s(en: "Restarts now into \(t.label)", zh: "马上重启到 \(t.label)")
    }
  }
}

// MARK: - 更新

enum PianoPack: CaseIterable { case metal, inference }

/// An enhancement pack's own manifest, read without root or network.
struct PianoPackInfo {
  var installed = false
  var detail = ""

  static func read(_ pack: PianoPack) -> PianoPackInfo {
    let (name, key) = pack == .metal ? ("directmetal", "a830_user_client") : ("directinfer", "piano_ane_control")
    let files = FileManager.default
    if let data = files.contents(atPath: "/private/var/piano/userland/files/\(name)/manifest.json"),
       let obj = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any] {
      let version = (obj["version"] as? String).map { $0.hasPrefix("v") ? $0 : "v\($0)" }
      let abi = ((obj["abi_requirements"] as? [String: Any])?[key] as? Int).map { "ABI \($0)" }
      return PianoPackInfo(installed: true, detail: [version ?? PianoL10n.s(en: "Installed", zh: "已安装"), abi].compactMap { $0 }.joined(separator: " · "))
    }
    let own = pack == .metal ? ["/private/var/ngpu/app-library/Frameworks/NativeAdrenoMetal6.bundle", "/Library/GPUBundles/NativeAdrenoMetal6.bundle"] : ["/usr/local/libexec/piano-aned-helper"]
    if own.contains(where: files.fileExists(atPath:)) { return PianoPackInfo(installed: true, detail: PianoL10n.s(en: "Came with the system", zh: "随系统内置")) }
    return PianoPackInfo(detail: PianoL10n.s(en: "Not installed", zh: "未安装"))
  }
}

struct PianoUpdatePage: View {
  let model: PianoSettingsModel
  @ObservedObject var store: PianoControlCenterStore

  var body: some View {
    let info = model.host?.info
    PianoGroup(header: PianoL10n.s(en: "Version", zh: "版本"), footer: store.updateFailure.map { PianoL10n.s(en: "The last update did not finish: \($0)", zh: "上次更新没有完成：\($0)") }) {
      if let version = store.newVersion {
        VStack(alignment: .leading, spacing: 0) {
          PianoRowLabel(title: PianoL10n.s(en: "New version \(version)", zh: "新版本 \(version)"), note: model.host?.newVersionHeadline) { EmptyView() }.lineLimit(2)
          HStack(spacing: 12) {
            update
            PianoPill(id: "menu.showChangelog", title: PianoL10n.s(en: "See what's new", zh: "看更新内容")) { model.host?.showChangelog() }
          }
          .padding(.horizontal, 16).padding(.bottom, 14)
        }
        PianoLine()
        PianoRowLabel(title: "UniXNU \(info?.systemVersion ?? "—")", note: info?.macOSLabel) { Text(PianoL10n.s(en: "Installed", zh: "已安装")).font(.system(size: 15)).foregroundStyle(.secondary) }
      } else {
        PianoRowLabel(title: "UniXNU \(info?.systemVersion ?? "—")", note: info?.macOSLabel) { update }
        PianoLine()
        PianoLinkRow(id: "menu.showChangelog", title: PianoL10n.s(en: "What's new…", zh: "更新日志…")) { model.host?.showChangelog() }
      }
      PianoLine()
      PianoLinkRow(id: "panel.upgrade", title: PianoL10n.s(en: "Install & Update…", zh: "安装与更新…"),
                   note: PianoL10n.s(en: "The newest version, or this one again as a repair; your data and apps stay", zh: "装最新版本，或重装当前版本来修复；个人数据和应用都保留")) { model.host?.askToUpgrade() }
    }
    PianoGroup(header: PianoL10n.s(en: "Enhancement packs", zh: "增强包"),
               footer: PianoL10n.s(en: "Paste the copied command into Terminal: it installs or updates the pack.", zh: "把复制的命令粘贴到「终端」里运行，就会安装或更新。")) {
      pack("packs.metal", .metal, PianoL10n.s(en: "DirectMetal (graphics)", zh: "DirectMetal（图形加速）"))
      PianoLine()
      pack("packs.inference", .inference, PianoL10n.s(en: "DirectInfer (AI on the NPU)", zh: "DirectInfer（NPU 上的 AI 加速）"))
    }
  }

  private var update: some View {
    PianoPill(id: "panel.update", title: store.updateButtonTitle, primary: store.newVersion != nil, enabled: store.updateAnswer != .checking) { store.triggerWirelessOTA() }
  }

  private func pack(_ id: String, _ pack: PianoPack, _ title: String) -> some View {
    PianoRowLabel(title: title, note: model.readPack(pack).detail) {
      PianoPill(id: id, title: model.copied == id ? PianoL10n.s(en: "Copied", zh: "已复制") : PianoL10n.s(en: "Copy Command", zh: "复制命令")) {
        model.copy("sudo piano-update install --pack \(pack == .metal ? "directmetal" : "directinfer")", as: id)
      }
    }
  }
}

// MARK: - 帮助与关于

struct PianoHelpPage: View {
  let model: PianoSettingsModel

  var body: some View {
    let info = model.host?.info
    PianoGroup(header: PianoL10n.s(en: "Something does not work?", zh: "哪里不对？")) {
      PianoLinkRow(id: "panel.report", title: PianoL10n.s(en: "Report a problem…", zh: "反馈问题…"),
                   note: PianoL10n.s(en: "Say what happened; you can read the logs before anything is sent", zh: "说说发生了什么；附上的日志，发送前可以先看")) { model.openFeedback() }
      PianoLine()
      PianoLinkRow(id: "panel.guide", title: PianoL10n.s(en: "Show the welcome guide again…", zh: "重新看一遍新手引导…")) { model.openGuide() }
    }
    PianoGroup(header: PianoL10n.s(en: "The group and the author", zh: "交流群和作者")) {
      PianoCommunityRow(model: model, community: model.community)
      PianoLine()
      HStack(spacing: 14) {
        PianoPicture(name: "xiaohongshu-avatar").frame(width: 52, height: 52).clipShape(Circle())
        VStack(alignment: .leading, spacing: 3) {
          Text(PianoL10n.s(en: "lenzhang · 爸爸的魔法工坊", zh: "爸爸的魔法工坊 · lenzhang")).font(.system(size: 15.5))
          Text(PianoL10n.s(en: "Xiaohongshu ID: 947800577", zh: "小红书号：947800577")).font(.system(size: 13)).foregroundStyle(.secondary)
        }
        Spacer(minLength: 0)
        PianoPicture(name: "follow-xiaohongshu").frame(width: 96, height: 96).clipShape(RoundedRectangle(cornerRadius: 8))
          .accessibilityLabel(PianoL10n.s(en: "QR code: follow on Xiaohongshu", zh: "二维码：在小红书关注"))
      }
      .padding(16)
    }
    .id("author")
    PianoGroup(header: PianoL10n.s(en: "The project", zh: "项目"), footer: "© lenzhang · GPL-2.0-or-later · BSD-2-Clause-Patent") {
      PianoLinkRow(id: "about.project", title: PianoL10n.s(en: "The project on GitHub", zh: "GitHub 项目主页"), symbol: "arrow.up.forward") { if let url = info?.projectURL { model.host?.open(url) } }
      PianoLine()
      PianoLinkRow(id: "about.notices", title: PianoL10n.s(en: "Third-party notices", zh: "第三方声明"), symbol: "arrow.up.forward") { if let url = info?.noticesURL { model.host?.open(url) } }
    }
  }
}

/// The users' group. Its code is for a phone held in front of the tablet: dark on white in both looks, with the quiet zone a reader needs.
struct PianoCommunityRow: View {
  let model: PianoSettingsModel
  let community: PianoCommunityModel

  var body: some View {
    let group = community.group
    HStack(spacing: 14) {
      VStack(alignment: .leading, spacing: 3) {
        Text(PianoL10n.s(en: "QQ group (in Chinese)", zh: "QQ 交流群")).font(.system(size: 15.5))
        Text(PianoL10n.s(en: "Number: ", zh: "群号：") + group.number + (group.name.isEmpty ? "" : " · " + group.name))
          .font(.system(size: 13)).foregroundStyle(.secondary).lineLimit(1)
        Text(PianoL10n.s(en: "Scan the code with QQ on your phone to join", zh: "用手机 QQ 扫码加入")).font(.system(size: 13)).foregroundStyle(.secondary)
          .fixedSize(horizontal: false, vertical: true)
        PianoPill(id: "community.copyNumber", title: model.copied == "community.copyNumber" ? PianoL10n.s(en: "Copied", zh: "已复制") : PianoL10n.s(en: "Copy Number", zh: "复制群号")) {
          model.copy(group.number, as: "community.copyNumber")
        }
        .padding(.top, 9)
      }
      Spacer(minLength: 0)
      if let code = community.code {
        Image(decorative: code, scale: 1).resizable().interpolation(.high).frame(width: 132, height: 132)
          .padding(14).background(.white, in: RoundedRectangle(cornerRadius: 8))
          .accessibilityElement().accessibilityAddTraits(.isImage)
          .accessibilityLabel(PianoL10n.s(en: "QR code: join the QQ group", zh: "二维码：加入 QQ 交流群"))
      }
    }
    .padding(16)
    .onAppear { community.draw() }
  }
}

// MARK: - 菜单栏

struct PianoBarPage: View {
  let model: PianoSettingsModel

  var body: some View {
    PianoGroup(header: PianoL10n.s(en: "Shown in the menu bar", zh: "菜单栏上显示"),
               footer: model.store.islandShown ? PianoL10n.s(
                 en: "Beside the Dynamic Island not all of them fit: the clocks go first, then memory and network speed.",
                 zh: "灵动岛旁边放不下全部内容时，先省去频率，再省去内存和网速。") : nil) {
      flag("cust.bar.cpu", .ErhaiFlagBarCpu, PianoL10n.s(en: "CPU load", zh: "CPU 占用"))
      PianoLine()
      flag("cust.bar.clock", .PianoBarClock, PianoL10n.s(en: "CPU clock", zh: "CPU 频率"))
      PianoLine()
      flag("cust.bar.gpu", .PianoBarGPU, PianoL10n.s(en: "GPU clock", zh: "GPU 频率"))
      PianoLine()
      flag("cust.bar.skin", .PianoBarSkin, PianoL10n.s(en: "Body temperature", zh: "机身温度"))
      PianoLine()
      flag("cust.bar.memory", .ErhaiFlagBarMemory, PianoL10n.s(en: "Memory", zh: "内存占用"))
      PianoLine()
      flag("cust.bar.network", .ErhaiFlagBarNetwork, PianoL10n.s(en: "Network speed", zh: "实时网速"))
      PianoLine()
      flag("cust.bar.power", .ErhaiFlagBarPower, PianoL10n.s(en: "Charging power", zh: "充电功率"))
      PianoLine()
      flag("cust.bar.powerBattery", .ErhaiFlagBarPowerOnBattery, PianoL10n.s(en: "Power used on battery", zh: "用电池时的耗电"))
    }
    PianoGroup(header: PianoL10n.s(en: "Network speed looks like", zh: "网速的样子")) {
      PianoChoiceRow(id: "cust.netStyle.single", title: PianoL10n.s(en: "One line", zh: "一行"), chosen: !model.flag(.ErhaiFlagBarNetDualStacked)) { model.set(.ErhaiFlagBarNetDualStacked, false) }
      PianoLine()
      PianoChoiceRow(id: "cust.netStyle.dual", title: PianoL10n.s(en: "Two lines, up and down", zh: "上下两行"), chosen: model.flag(.ErhaiFlagBarNetDualStacked)) { model.set(.ErhaiFlagBarNetDualStacked, true) }
    }
    PianoGroup(header: PianoL10n.s(en: "New numbers every", zh: "多久更新一次数字"), footer: PianoL10n.s(en: "Less often uses less power.", zh: "间隔越长越省电。")) {
      ForEach([1, 2, 5, 10], id: \.self) { n in
        if n != 1 { PianoLine() }
        PianoChoiceRow(id: "cust.refresh.\(n)", title: n == 1 ? PianoL10n.s(en: "1 second", zh: "1 秒") : PianoL10n.s(en: "\(n) seconds", zh: "\(n) 秒"),
                       chosen: model.refreshSeconds == Double(n)) { model.host?.refreshSeconds = Double(n); model.hostChanged() }
      }
    }
    PianoGroup(header: PianoL10n.s(en: "An icon of its own in the menu bar", zh: "单独放一个图标到菜单栏")) {
      ForEach(model.host?.controls ?? [], id: \.identifier) { c in
        if c.identifier != model.host?.controls.first?.identifier { PianoLine() }
        PianoSwitchRow(id: "cust.place.bar.\(c.identifier)", title: c.label, isOn: model.inBar(c)) { model.host?.setControl(c, inBar: $0); model.hostChanged() }
      }
    }
    PianoGroup {
      PianoSwitchRow(id: "cust.launchAtLogin", title: PianoL10n.s(en: "Open Piano Monitor at login", zh: "登录时自动打开 Piano Monitor"), isOn: model.launchesAtLogin) {
        model.host?.launchesAtLogin = $0
        model.hostChanged()
      }
      PianoLine()
      PianoLinkRow(id: "cust.reset", title: PianoL10n.s(en: "Put this page back to its defaults", zh: "把这一页恢复成默认"), symbol: "arrow.counterclockwise") { model.host?.resetPrefs(); model.hostChanged() }
      PianoLine()
      PianoLinkRow(id: "menu.quitApp", title: PianoL10n.s(en: "Quit Piano Monitor", zh: "退出 Piano Monitor"),
                   note: PianoL10n.s(en: "The menu bar item goes away until you open the app again", zh: "菜单栏上的图标会消失，直到再次打开应用"), symbol: "xmark.circle") { model.host?.quit() }
    }
  }

  private func flag(_ id: String, _ flag: ErhaiFlag, _ title: String) -> some View {
    PianoSwitchRow(id: id, title: title, isOn: model.flag(flag)) { model.set(flag, $0) }
  }
}
