// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// What the panel's first card and the page 电量与性能 say, made from one sample. No view, no clock: the words are tested on any Mac.
import Foundation

struct PianoReading: Equatable {
  enum Supply: Equatable { case unknown, charging, full, resting, helping, battery }
  /// How the tablet answers to its own warmth.
  enum Heat: Equatable { case normal, warm, slowed }
  struct Line: Equatable, Identifiable {
    var id: String { title }
    let title: String, value: String
  }

  static let warmAtC = 43.0

  var percent: Int?
  var supply = Supply.unknown
  var minutes: Int?            // to full or to empty
  var skinC: Double?
  var heat = Heat.normal
  var power: [Line] = []
  var speed: [Line] = []
  var battery: [Line] = []

  init() {}

  init(sample s: Sample, samples: PianoSamples, hz: Double) {
    let p = samples.power, b = s.battery
    percent = p.valid.boolValue ? Int(p.percent) : b.pct.map { Int($0) }
    let online = p.valid.boolValue ? p.online.boolValue : b.external ?? false
    let charging = p.valid.boolValue ? p.charging.boolValue : b.charging ?? false
    if percent != nil {
      if !online { supply = .battery }
      else if charging { supply = .charging }
      else if (b.packWatts ?? 0) < -0.5 { supply = .helping }      // the charger gives less than the tablet needs
      else if p.fullyCharged.boolValue || percent == 100 { supply = .full }
      else { supply = .resting }
    }
    let left = supply == .charging ? p.timeToFullMin : supply == .battery ? p.timeToEmptyMin : 0
    minutes = left > 0 && left < 6000 ? Int(left) : nil
    skinC = s.skinMC.map { $0 / 1000 }
    let slowed = samples.thermal.rawValue >= ProcessInfo.ThermalState.serious.rawValue
      || s.clusters.contains { ($0.limitMhz ?? .infinity) < ($0.ceilMhz ?? 0) }
    let warm = (skinC ?? 0) >= Self.warmAtC || samples.thermal.rawValue >= ProcessInfo.ThermalState.serious.rawValue
    heat = !warm ? .normal : slowed ? .slowed : .warm

    func t(_ en: String, _ zh: String) -> String { PianoL10n.s(en: en, zh: zh) }
    func watts(_ w: Double) -> String { String(format: "%.1f W", abs(w) < 0.05 ? 0 : w) }
    func celsius(_ c: Double) -> String { String(format: "%.0f°C", c) }
    func ghz(_ mhz: Double) -> String { String(format: "%.2f GHz", mhz / 1000) }
    func add(_ lines: inout [Line], _ title: String, _ value: String?) { if let value { lines.append(Line(title: title, value: value)) } }

    if online { add(&power, t("From the charger", "充电器输入"), b.inputMw.map { watts($0 / 1000) }) }
    add(&power, t("Whole tablet uses", "整机用电"), b.sysWatts.map(watts))
    add(&power, t("Into the battery", "充入电池"), b.packWatts.flatMap { $0 >= 0.05 ? watts($0) : nil })
    add(&power, t("Out of the battery", "电池放电"), b.packWatts.flatMap { $0 <= -0.05 ? watts(-$0) : nil })

    add(&speed, t("Body temperature", "机身温度"), skinC.map(celsius))
    add(&speed, t("CPU load", "CPU 占用"), samples.cpu.valid.boolValue ? String(format: "%.0f%%", samples.cpu.totalPercent) : nil)
    let clocks = s.clusters.compactMap(\.nowMhz)
    add(&speed, t("CPU clock", "CPU 频率"), clocks.isEmpty ? nil : clocks.map(ghz).joined(separator: " · "))
    add(&speed, t("GPU clock", "GPU 频率"), s.gpu.have ? String(format: "%.0f MHz", s.gpu.mhz) : nil)
    let m = samples.memory
    add(&speed, t("Memory", "内存"), m.valid.boolValue
      ? String(format: "%.1f / %.0f GB", Double(m.usedBytes) / 1_073_741_824, Double(m.totalBytes) / 1_073_741_824) : nil)
    add(&speed, t("Display", "屏幕"), hz >= 1 ? String(format: "%.0f Hz", hz) : nil)

    add(&battery, t("Battery temperature", "电池温度"), s.battMC.map { celsius($0 / 1000) })
    add(&battery, t("Health", "健康度"), p.healthValid.boolValue ? String(format: "%.0f%%", p.healthPct) : nil)
    add(&battery, t("Charge cycles", "循环次数"), p.cyclesValid.boolValue ? "\(p.cycleCount)" : nil)
  }

  var supplyText: String {
    let text: String
    switch supply {
    case .unknown: return PianoL10n.s(en: "Battery state not known", zh: "读不到电池状态")
    case .charging: text = PianoL10n.s(en: "Charging", zh: "正在充电")
    case .full: return PianoL10n.s(en: "Full, runs on the charger", zh: "已充满，充电器直接供电")
    case .resting: return PianoL10n.s(en: "On the charger, not charging", zh: "充电器直接供电，电池不充")
    case .helping: return PianoL10n.s(en: "Weak charger, battery helps", zh: "充电器不够，电池也在用")
    case .battery: text = PianoL10n.s(en: "On battery", zh: "正在用电池")
    }
    guard let minutes else { return text }
    let h = minutes / 60, m = minutes % 60
    let time = h == 0 ? PianoL10n.s(en: "\(m) min", zh: "\(m) 分钟")
      : m == 0 ? PianoL10n.s(en: "\(h) h", zh: "\(h) 小时") : PianoL10n.s(en: "\(h) h \(m) min", zh: "\(h) 小时 \(m) 分钟")
    return text + (supply == .charging ? PianoL10n.s(en: ", full in \(time)", zh: "，约 \(time)充满") : PianoL10n.s(en: ", \(time) left", zh: "，约剩 \(time)"))
  }

  var heatText: String {
    if skinC == nil { return PianoL10n.s(en: "No reading", zh: "读不到温度") }
    return heat == .normal ? PianoL10n.s(en: "Normal", zh: "温度正常") : PianoL10n.s(en: "Hot", zh: "偏热")
  }

  /// What the tablet does about the heat; nil while there is nothing to say.
  var heatSentence: String? {
    switch heat {
    case .normal: return nil
    case .warm: return PianoL10n.s(en: "If it gets hotter, the tablet slows itself down.", zh: "如果再热一些，平板会自动降低速度。")
    case .slowed: return PianoL10n.s(en: "The tablet has slowed itself down until it is cooler.", zh: "平板已自动降低速度，凉下来就恢复。")
    }
  }
}

/// A text for a bug report: numbers and versions, nothing that names the tablet or its owner.
enum PianoDiagnostics {
  private static let rules: [(String, String)] = [
    (#"(?im)^(\s*(?:serial(?:\s*number)?|ioplatformserialnumber|sn)\s*[:=]\s*).*$"#, "$1<redacted>"),
    (#"(?i)(\b(?:ssid|wifi[_\s]?name)\s*[:=]\s*)(?:"[^"]*"|'[^']*'|[^\s,;]+)"#, "$1<redacted>"),
    (#"\b[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}\b"#, "<uuid>"),
    (#"\b(?:[0-9A-Fa-f]{2}[:\-]){5}[0-9A-Fa-f]{2}\b"#, "<mac>"),
    (#"\b(?:25[0-5]|2[0-4]\d|1?\d?\d)(?:\.(?:25[0-5]|2[0-4]\d|1?\d?\d)){3}\b"#, "<ip>"),
    (#"(?<![A-Za-z0-9_:])(?:[0-9A-Fa-f]{1,4}:){2,7}[0-9A-Fa-f]{1,4}(?:%[A-Za-z0-9_]+)?(?![A-Za-z0-9_:])"#, "<ipv6>"),
    (#"(?<![A-Za-z0-9_:])(?:(?:[0-9A-Fa-f]{1,4}:){0,6}[0-9A-Fa-f]{1,4})?::(?:[0-9A-Fa-f]{1,4}(?::[0-9A-Fa-f]{1,4}){0,6})?(?:%[A-Za-z0-9_]+)?(?![A-Za-z0-9_:])"#, "<ipv6>"),
    (#"/Users/[^/\s]+"#, "/Users/<redacted>"),
  ]

  static func redact(_ raw: String) -> String {
    rules.reduce(raw) { $0.replacingOccurrences(of: $1.0, with: $1.1, options: .regularExpression) }
  }
}
