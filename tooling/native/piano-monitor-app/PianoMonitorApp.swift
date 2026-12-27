/* PianoMonitorApp.swift - the menu-bar monitor: label, popover with sparklines, launch at login.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026, Leo Zhang. All rights reserved.
 *
 * The data side is MonitorCore.swift (the same parsers and sources as piano-top). The app is
 * LSUIElement (no Dock icon) and reads kernel metrics through sysctls and the IORegistry.
 */
import AppKit
import SwiftUI
import ServiceManagement

@main
struct PianoMonitorMain {
  @MainActor static func main() {
    var fixtures = ""
    var args = Array(CommandLine.arguments.dropFirst())
    if let at = args.firstIndex(of: "--selftest") {
      args.remove(at: at)
      if let at = args.firstIndex(of: "--fixtures"), at + 1 < args.count { fixtures = args[at + 1] }
      let fail = MonitorSelfTest.run(fixtures: fixtures)
      exit(fail == 0 ? 0 : 1)
    }
    if let command = args.first, LoginItems.commands.contains(command) {
      do { try LoginItems.run(command, arguments: Array(args.dropFirst())) }
      catch { fputs("Piano Monitor: \(error)\n", stderr); exit(1) }
      return
    }
    PianoRunPanel(PianoServices())
  }
}

// The menu and the five-minute view share MonitorModel's sample, history and session lifecycle.
@MainActor
final class PianoServices: NSObject, @preconcurrency PianoPanelServices {
  private let monitor = MonitorModel()
  private let boot = PanelBoot(probe: InstalledBootTargetProbe(), request: BootFlagClient.request)
  private var clocks = MenuLabel.fallback
  var barText: String { clocks.text }
  var barWidthSample: String { clocks.widthSample }
  var sampling: Bool { monitor.samplingInterval != nil }

  var historyView: NSView {
    let view = NSHostingView(rootView: PianoHistory(model: monitor))
    view.sizingOptions = [.intrinsicContentSize]
    return view
  }

  func startSampling(_ tick: @escaping () -> Void) { monitor.onSample = tick }
  func setClosedInterval(_ seconds: Double) { monitor.setClosedInterval(seconds) }
  func setPanelOpen(_ open: Bool) {
    if open { monitor.refreshChargeLimit() }
    monitor.setPopoverOpen(open)
  }
  func loginEnabled(_ enabled: Bool) -> String? {
    do { try LoginItems.setMainEnabled(enabled); return nil }
    catch { return error.localizedDescription }
  }
  func bootState() -> PianoBootState { boot.snapshot() }
  func performBoot(_ identifier: String, persistent: Bool) -> String? {
    boot.perform(identifier, persistent: persistent)
  }

  func update(_ details: UnsafeMutablePointer<ErhaiPanelDetails>,
                     power: UnsafeMutablePointer<ErhaiPowerSample>) {
    let s = monitor.sample
    clocks = MenuLabel.reading(sample: s, cpuMhz: s.clusters.compactMap(\.nowMhz).max(),
                               defaults: .standard, includePower: false)
    Self.merge(s, into: &details.pointee, power: &power.pointee)
  }

  static func merge(_ s: Sample, into d: inout ErhaiPanelDetails, power: inout ErhaiPowerSample) {
    if !s.clusters.isEmpty {
      d.available.insert(.clusterFreq)
      withUnsafeMutableBytes(of: &d.clusters) { raw in
        let slots = raw.bindMemory(to: ErhaiClusterInfo.self)
        let clusters = s.clusters.prefix(slots.count)
        d.clusterCount = UInt32(clusters.count)
        for (i, c) in clusters.enumerated() {
          slots[i] = ErhaiClusterInfo(cores: 0, freqValid: ObjCBool(c.nowMhz != nil), mhz: c.nowMhz ?? 0,
                                      limitMhz: c.limitMhz ?? c.ceilMhz ?? 0)
        }
      }
    }
    if let skin = s.skinMC { d.skinTempValid = true; d.skinTempC = skin / 1000 }
    if s.gpu.have {
      d.gpuTempValid = true
      d.gpuTempC = s.gpu.rawDC / 10
      d.gpuFreqValid = true
      d.gpuMaxMhz = s.gpu.capMhz
    }
    let b = s.battery
    if let input = b.inputMw { power.inputW = input / 1000 }
    if let pack = b.packWatts { power.batteryW = pack }
    if let system = b.sysWatts { power.loadW = system }
    if let v = b.vbusMv { power.inputMv = UInt32(clamping: Int(v)) }
    if let a = b.ibusMa { power.inputMa = UInt32(clamping: Int(a)) }
  }
}

private struct PianoHistory: View {
  let model: MonitorModel
  @AppStorage("showCPU") private var showCPU = true
  @AppStorage("showGPU") private var showGPU = true
  @AppStorage("showTemp") private var showTemp = true
  @AppStorage("showPower") private var showPower = true

  var body: some View {
    VStack(alignment: .leading, spacing: 10) {
      if model.sample.keyboardLinkFailed {
        Label("键盘连接失败 / keyboard link failed", systemImage: "exclamationmark.triangle")
      }
      if model.sample.clusters.isEmpty && !model.sample.gpu.have {
        Text("no piano data on this machine")
          .font(.caption).foregroundStyle(.secondary)
      }
      Section {
        if showCPU {
          Row(title: "CPU",
              value: model.sample.clusters.isEmpty
                ? "n/a"
                : model.sample.clusters.map { "c\($0.id) \(MenuLabel.ghz($0.nowMhz ?? 0))" }
                  .joined(separator: "  "),
              history: model.history, metric: \.cpuMhz, unit: "MHz")
          if let ps = model.sample.powerState {
            Text("power_state \(ps)").font(.caption2).foregroundStyle(.secondary)
          }
        }
        if showGPU {
          Row(title: "GPU",
              value: model.sample.gpu.have
                ? String(format: "%.0f MHz  L%.0f  cap %.0f  %@", model.sample.gpu.mhz,
                         model.sample.gpu.lvl, model.sample.gpu.capMhz,
                         model.sample.gpu.why.isEmpty ? "-" : model.sample.gpu.why)
                : "n/a",
              history: model.history, metric: \.gpuMhz, unit: "MHz")
        }
        if showTemp {
          let skin = model.sample.skinMC.map { $0 / 1000.0 }
          let gpuRaw = model.sample.gpu.have ? model.sample.gpu.rawDC / 10.0 : nil
          let batt = model.sample.battMC.map { $0 / 1000.0 }
          Row(title: "Temps",
              value: String(format: "skin %@  GPU %@  batt %@",
                            tempStr(skin), tempStr(gpuRaw), tempStr(batt)),
              history: model.history, metric: \.skinC, unit: "°C")
        }
        if showPower {
          let b = model.sample.battery
          VStack(alignment: .leading, spacing: 2) {
            Text("充电器输入 / Input").font(.caption).bold()
            Text(b.inputDetail)
            Text("电池 / Battery").font(.caption).bold()
            Text(b.batteryDetail)
          }
          .font(.system(size: 11, design: .monospaced))
          .fixedSize(horizontal: false, vertical: true)
          Row(title: "系统功耗 / System", value: b.systemDetail,
              history: model.history, metric: \.watts, unit: "W")
          if model.chargeLimitAvailable {
            Toggle("80% 充电上限与旁路 / 80% Charge Limit", isOn: Binding(
              get: { model.chargeLimit },
              set: { model.setChargeLimit($0) }
            ))
            .font(.caption)
          }
        }
      }
      if !model.sample.policy.isEmpty {
        Divider()
        Text(model.sample.policy)
          .font(.system(size: 9, design: .monospaced))
          .foregroundStyle(.secondary)
          .fixedSize(horizontal: false, vertical: true)
      }
    }
    .frame(width: CGFloat(kInnerWidth - 2 * kInset), alignment: .leading)
    .fixedSize(horizontal: false, vertical: true)
  }

  private func tempStr(_ v: Double?) -> String { v.map { String(format: "%.1f°C", $0) } ?? "-" }

}

struct Row: View {
  let title: String
  let value: String
  let history: [HistoryPoint]
  let metric: (HistoryPoint) -> Double?
  let unit: String

  var body: some View {
    VStack(alignment: .leading, spacing: 2) {
      HStack {
        Text(title).font(.caption).bold()
        Spacer()
        Text(value).font(.system(size: 11, design: .monospaced))
      }
      Sparkline(history: history, metric: metric)
        .frame(height: 28)
        .background(.quinary, in: RoundedRectangle(cornerRadius: 4))
      Text("5 min · \(unit)").font(.caption2).foregroundStyle(.secondary)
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
      ctx.stroke(path, with: .color(.accentColor), style: StrokeStyle(lineWidth: 1.2, lineJoin: .round))
    }
  }
}
