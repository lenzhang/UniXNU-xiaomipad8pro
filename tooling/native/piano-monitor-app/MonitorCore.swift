/* MonitorCore.swift - the PianoMonitor app's data side: the same sources and parsers as
 * tooling/native/piano-top (monitor_parse.h), the sampler and the fixture selftest.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026, Leo Zhang. All rights reserved.
 *
 * Sources (all world-readable, no root):
 *   sysctl machdep.piano_cpufreq_state  per-cluster MHz, skin_mC, charger_mw, soc_pct, batt_mC
 *   sysctl machdep.piano_gpu_state      GPU MHz/lvl/cap/why + deci-C temperatures
 *   sysctl machdep.piano_policy         human status text, shown as-is
 *   sysctl machdep.piano_power_charge   on a charger: the input and the battery over 10 s, the pump, the charger's offers
 *   ioreg  AppleSmartBattery: BatteryData, ChargerData, AdapterDetails, PowerTelemetryData;
 *          its parent's PianoLastCharge
 */
import Foundation
import AppKit
import CoreGraphics
import IOKit
import Observation
import os

struct Cluster {
  var id: Int
  var nowMhz: Double?
  var ceilMhz: Double?
  var perfcapMhz: Double?
  var limitMhz: Double?
}

struct GpuState {
  var have = false
  var mhz = 0.0
  var lvl = 0.0
  var capMhz = 0.0
  var why = ""
  var bind = ""
  var skinDC = 0.0, rawDC = 0.0, filtDC = 0.0, xoDC = 0.0
}

struct BatteryState {
  var voltageMv: Double?
  var instantMa: Double?        // negative = discharging
  var pct: Double?
  var tempCC: Double?           // centi-C
  var netMw: Double?            // BatteryPower, + charging
  var inputMw: Double?
  var ibusMa: Double?
  var vbusMv: Double?
  var external: Bool?
  var charging: Bool?
  var path: String?
  var lastCharge: String?
  var loadMw: Double?
  var limitPct: Int?
  var held = false
  var minutes: Int?
  var cycles: Int?
  var healthPct: Double?

  static func fromPowerSource(_ d: [String: Any]) -> BatteryState {
    guard d["TelemetryValid"] as? Bool == true,
          let power = d["PowerTelemetryData"] as? [String: NSNumber] else { return BatteryState() }
    let data = d["BatteryData"] as? [String: Any]
    let charger = d["ChargerData"] as? [String: Any]
    var b = BatteryState()
    b.voltageMv = (d["Voltage"] as? NSNumber)?.doubleValue
    b.instantMa = (d["InstantAmperage"] as? NSNumber).map { Double($0.int32Value) }
    b.tempCC = (d["Temperature"] as? NSNumber)?.doubleValue
    b.pct = (d["CurrentCapacity"] as? NSNumber)?.doubleValue
    b.external = d["ExternalConnected"] as? Bool
    b.charging = d["IsCharging"] as? Bool
    b.netMw = power["BatteryPower"].map { Double($0.int64Value) }
    b.loadMw = power["SystemLoad"]?.doubleValue
    // A weak source still delivers its input after ExternalConnected reports the battery.
    if d["AppleRawExternalConnected"] as? Bool == true {
      b.inputMw = power["SystemPowerIn"]?.doubleValue
      b.ibusMa = power["SystemCurrentIn"]?.doubleValue
      b.vbusMv = power["SystemVoltageIn"]?.doubleValue
      b.path = (d["AdapterDetails"] as? [String: Any])?["Description"] as? String
    }
    if d["PianoChargeLimitEnabled"] as? Bool == true { b.limitPct = (d["PianoChargeStop"] as? NSNumber)?.intValue }
    b.held = ((charger?["NotChargingReason"] as? NSNumber)?.intValue ?? 0) & (1 << 24) != 0
    if let m = (d[b.charging == true ? "AvgTimeToFull" : "AvgTimeToEmpty"] as? NSNumber)?.intValue,
       m > 0 && m < 65535 { b.minutes = m }
    b.cycles = (data?["CycleCount"] as? NSNumber)?.intValue
    if let design = (data?["DesignCapacity"] as? NSNumber)?.doubleValue, design > 0,
       let nominal = (data?["NominalChargeCapacity"] as? NSNumber)?.doubleValue {
      b.healthPct = min(100, nominal * 100 / design)
    }
    return b
  }

  var details: String {
    var items = [String]()
    if let limitPct { items.append(held ? "已按设置停在 \(limitPct)% / Stopped at your \(limitPct)% limit" : "充到 \(limitPct)% 就停 / Stops at \(limitPct)%") }
    if let minutes { items.append(charging == true ? "充满 / Full in \(minutes) min" : "剩余 / Left \(minutes) min") }
    if let cycles { items.append("循环 / Cycles \(cycles)") }
    if let healthPct { items.append(String(format: "健康 / Health %.0f%%", healthPct)) }
    return items.joined(separator: " · ")
  }
  var watts: Double? {          // V x A, negative = discharging
    guard let v = voltageMv, let a = instantMa else { return nil }
    return v * a / 1e6
  }
  var packWatts: Double? { netMw.map { $0 / 1000 } ?? watts }
  var sysWatts: Double? {
    if let loadMw { return loadMw / 1000 }
    guard let pack = packWatts else { return nil }
    if let input = inputMw { return input / 1000.0 - pack }
    return external == false ? -pack : nil
  }

  private func format(_ value: Double?, _ pattern: String) -> String {
    value.map { String(format: pattern, $0) } ?? "-"
  }
  var signedPack: String {
    guard let w = packWatts else { return "-" }
    if abs(w) < 0.05 { return "0.0 W" }
    let sign = w < 0 ? "-" : "+"
    return sign + String(format: "%.1f W", abs(w))
  }
  var menuPower: String {
    guard let external else { return "-" }
    return (external ? "⚡" : "") + signedPack
  }
  var inputDetail: String {
    let w = format(inputMw.map { $0 / 1000 }, "%.1f W")
    return "\(w) · VBUS \(format(vbusMv, "%.0f mV")) · IBUS \(format(ibusMa, "%.0f mA")) · \(path ?? "-")"
  }
  var batteryDetail: String {
    let state = held ? "held" : packWatts.map { $0 < 0 ? "discharging" : $0 > 0 ? "charging" : "idle" } ?? "-"
    let v = format(voltageMv.map { $0 / 1000 }, "%.3f V")
    return "\(signedPack) · \(v) · \(format(instantMa, "%+.0f mA")) · \(state) · \(format(pct, "%.0f%%"))"
  }
  var systemDetail: String { format(sysWatts, "%.1f W") }
}

/// What machdep.piano_power_charge says of a charge (package/PianoPower: PianoPower.cpp, ChargePumpStatus.h). Nothing here names a charger.
struct ChargeState: Equatable {
  struct Offer: Equatable { var minMv, maxMv, ma: Double }   // one entry of the charger's list
  var inputMw: Double?          // the means of the last 10 s
  var batteryMw: Double?
  var pumpRuns = false          // the fast charging stage carries the current
  var limit: String?            // what holds the pump back (by=), while it has the charger
  var gate = ""                 // what keeps the pump from starting
  var turnGate: String?         // ... and did when its turn came on this plug
  var verified = false          // the charger passed Xiaomi's own check
  var askMv: Double?, askMa: Double?, busMv: Double?
  var cellMv: Double?           // the fuller pack's cells
  var batteryC: Double?
  var offers: [Offer] = []      // the charger's list now; empty without one
  var bestOffers: [Offer] = []  // the strongest since it was plugged in
}

extension BatteryState {
  /// Input and battery as their means over 10 s, and the tablet's own use as what is left: the three add up and do not jump.
  func averaged(_ c: ChargeState) -> BatteryState {
    guard inputMw != nil, let input = c.inputMw, let pack = c.batteryMw else { return self }
    var b = self
    (b.inputMw, b.netMw, b.loadMw) = (input, pack, max(0, input - pack))
    return b
  }
}

struct Sample {
  var at = Date()
  var clusters: [Cluster] = []
  var skinMC: Double?
  var chargerMw: Double?
  var socPct: Double?
  var battMC: Double?
  var powerState: String?
  var gpu = GpuState()
  var qual607: Int = -1
  var keyboardLinkFailed = false
  var battery = BatteryState()
  var charge = ChargeState()
  var policy = ""
}

enum MonitorParse {
  // PianoLastCharge is a sibling of PianoCharge. The two peaks can be from different samples.
  static func lastCharge(_ d: [String: Any]) -> String {
    func number(_ key: String) -> UInt64? { (d[key] as? NSNumber)?.uint64Value }
    func value(_ key: String) -> String { number(key).map(String.init) ?? "–" }
    func watts(_ key: String) -> String {
      number(key).map { String(format: "%.2f W", Double($0) / 1000) } ?? "–"
    }
    func label(_ key: String, _ names: [String]) -> String {
      guard let i = number(key), i < UInt64(names.count) else { return value(key) }
      return names[Int(i)]
    }
    let path = label("Path", ["Base", "Fixed PD", "Serial pump", "PPS", "QC"])
    let reason = label("PathReason", ["In use", "Offline", "Non-PD", "List unavailable", "No fixed PDO",
      "Backoff", "Cell limit", "No input limit", "Pump declined", "Pump backoff", "Pump blocked",
      "Pump fault", "Pump done", "No APDO", "PPS exhausted"])
    let protocolName = d["Protocol"] as? String ?? "–"
    var lines = ["#\(value("Completion")) · \(value("DurationMS")) ms · \(path)",
                 "Peak input \(watts("PeakMW")) · net \(watts("PeakNetBatteryMW"))",
                 "Net peak mode \(protocolName) · \(value("Samples")) samples"]
    if d["PathReason"] != nil { lines.append("Last reason · \(reason)") }
    if (number("PPSLimitMA") ?? 0) > 0 {
      lines.append("PPS \(value("PPSMinMV"))–\(value("PPSMaxMV")) mV · \(value("PPSLimitMA")) mA")
    }
    if (number("PPSMV") ?? 0) > 0 {
      lines.append("Accepted \(value("PPSMV")) mV · \(value("PPSMA")) mA")
    }
    if let data = d["SourcePDOs"] as? Data, data.count >= 4 {
      let words = data.withUnsafeBytes { bytes in
        stride(from: 0, through: bytes.count - 4, by: 4).map {
          String(format: "%08x", UInt32(littleEndian: bytes.loadUnaligned(fromByteOffset: $0, as: UInt32.self)))
        }
      }
      lines.append("PDOs " + words.joined(separator: " "))
    }
    return lines.joined(separator: "\n")
  }

  /* key=value tokenizer; a bare "cN" selects the cluster; '|' sections are skipped over */
  static func cpufreqState(_ s: String) -> (clusters: [Cluster], skinMC: Double?, chargerMw: Double?,
                                            socPct: Double?, battMC: Double?, battValid: Bool,
                                            powerState: String?) {
    var clusters: [Int: Cluster] = [:]
    var cur = -1
    var skinMC: Double?, chargerMw: Double?, socPct: Double?, battMC: Double?
    var battValid = false
    var powerState: String?
    for tok in s.split(whereSeparator: { " \t\n|".contains($0) }) {
      if tok.count >= 2, tok.first == "c", let n = Int(tok.dropFirst()) {
        cur = n
        continue
      }
      guard let eq = tok.firstIndex(of: "=") else { continue }
      let key = tok[tok.startIndex..<eq]
      let val = tok[tok.index(after: eq)...]
      let num = Double(val)
      switch key {
      case "skin_mC": skinMC = num
      case "charger_mw": chargerMw = num
      case "soc_pct": socPct = num
      case "batt_mC": battMC = num
      case "batt_valid": battValid = val == "1"
      case "power_state": powerState = String(val)
      case "now_mhz", "ceil_mhz", "perfcap_mhz", "limit_mhz":
        guard cur >= 0, num != nil else { break }
        var c = clusters[cur] ?? Cluster(id: cur, nowMhz: nil, ceilMhz: nil, perfcapMhz: nil, limitMhz: nil)
        switch key {
        case "now_mhz": c.nowMhz = num
        case "ceil_mhz": c.ceilMhz = num
        case "perfcap_mhz": c.perfcapMhz = num
        default: c.limitMhz = num
        }
        clusters[cur] = c
      default: break
      }
    }
    let ids = clusters.keys.sorted()
    return (ids.map { clusters[$0]! }, skinMC, chargerMw, socPct, battMC, battValid, powerState)
  }

  static func chargeState(_ s: String) -> ChargeState {
    var c = ChargeState()
    func number(_ text: some StringProtocol) -> Double? { Double(text.prefix { $0.isNumber || $0 == "-" }) }
    func offers(_ text: Substring?) -> [ChargeState.Offer] {   // "3600-10000/3950,5000/3000", "-" without one
      (text ?? "").split(separator: ",").compactMap { entry in
        let halves = entry.split(separator: "/")
        guard halves.count == 2, let ma = Double(halves[1]) else { return nil }
        let volts = halves[0].split(separator: "-").compactMap { Double($0) }
        guard let low = volts.first, let high = volts.last else { return nil }
        return .init(minMv: low, maxMv: high, ma: ma)
      }
    }
    for line in s.split(separator: "\n") {
      let words = line.split(separator: " ")
      func value(_ key: String, after start: Int = 0) -> Substring? {
        words.dropFirst(start).first { $0.hasPrefix(key + "=") }?.dropFirst(key.count + 1)
      }
      if line.hasPrefix("input-power:"), let pack = words.firstIndex(where: { $0.hasPrefix("battery=") }) {
        func mean(_ from: Int, _ to: Int) -> Double? {   // "avg10s=33215 mW (16 readings)"; no reading, no mean
          guard let at = words[from..<to].firstIndex(where: { $0.hasPrefix("avg10s=") }), at + 2 < to,
                let readings = Int(words[at + 2].dropFirst()), readings > 0 else { return nil }
          return Double(words[at].dropFirst(7))
        }
        (c.inputMw, c.batteryMw) = (mean(0, pack), mean(pack, words.count))
      } else if line.hasPrefix("pump state=") {
        let state = value("state") ?? ""
        c.pumpRuns = (state == "cc" || state == "cv") && value("by") != nil
        c.limit = c.pumpRuns ? (state == "cv" ? "cv" : value("by").map(String.init)) : nil
        c.gate = value("gate").map(String.init) ?? ""
        c.turnGate = value("turn").map { String($0.prefix { $0 != "@" }) }
        c.verified = value("auth") == "yes"
        let ask = value("ask")?.split(separator: "/") ?? []
        if ask.count == 2 { (c.askMv, c.askMa) = (number(ask[0]), number(ask[1])) }
        c.busMv = value("bus").flatMap(number)
        c.cellMv = value("cell").flatMap { $0.split(separator: "-").last }.flatMap(number)
        c.batteryC = value("tbat").flatMap(number).map { $0 / 10 }
      } else if line.hasPrefix("source-lists:"), let best = value("best"), best != "-" {
        (c.offers, c.bestOffers) = (offers(value("now")), offers(best))
      }
    }
    return c
  }

  static func gpuState(_ s: String) -> GpuState {
    var g = GpuState()
    let trimmed = s.trimmingCharacters(in: .whitespacesAndNewlines)
    g.have = trimmed.hasPrefix("at_")       // "none (the fullopp guard has not reported yet)"
    for tok in trimmed.split(whereSeparator: { " \t\n".contains($0) }) {
      guard let eq = tok.firstIndex(of: "=") else { continue }
      let key = tok[tok.startIndex..<eq]
      let val = tok[tok.index(after: eq)...]
      let num = Double(val)
      switch key {
      case "mhz": g.mhz = num ?? 0
      case "lvl": g.lvl = num ?? 0
      case "cap_mhz": g.capMhz = num ?? 0
      case "why": g.why = String(val)
      case "bind": g.bind = String(val)
      case "skin_dC": g.skinDC = num ?? 0
      case "raw_dC": g.rawDC = num ?? 0
      case "filt_dC": g.filtDC = num ?? 0
      case "xo_dC": g.xoDC = num ?? 0
      default: break
      }
    }
    return g
  }

  /* ioreg plaintext of the PianoPower subtree: the first "Key" = value wins */
  static func ioregBattery(_ s: String) -> BatteryState {
    var b = BatteryState()
    func value(_ key: String) -> String? {
      guard let r = s.range(of: "\"\(key)\"") else { return nil }
      var i = r.upperBound
      while i < s.endIndex, s[i] == " " { i = s.index(after: i) }
      guard i < s.endIndex, s[i] == "=" else { return nil }
      i = s.index(after: i)
      while i < s.endIndex, s[i] == " " { i = s.index(after: i) }
      let start = i
      if i < s.endIndex, s[i] == "\"" {                    // a quoted string value
        i = s.index(after: i)
        while i < s.endIndex, s[i] != "\"" { i = s.index(after: i) }
        if i < s.endIndex { i = s.index(after: i) }        // through the closing quote
      } else {
        while i < s.endIndex, !" ,}\n".contains(s[i]) { i = s.index(after: i) }
      }
      return String(s[start..<i])
    }
    func str(_ key: String) -> String? {
      guard let v = value(key) else { return nil }
      return v.hasPrefix("\"") ? String(v.dropFirst().dropLast()) : v
    }
    func num(_ key: String) -> Double? {
      guard let v = value(key) else { return nil }
      if let n = Int64(v) { return Double(n) }
      return UInt64(v).map { Double(Int64(bitPattern: $0)) }
    }
    func flag(_ key: String) -> Bool? {
      guard let v = value(key) else { return nil }
      if v == "Yes" { return true }
      if v == "No" { return false }
      return uInt(v) != nil ? Int(v) != 0 : nil
    }
    func uInt(_ v: String) -> UInt64? { UInt64(v) }
    b.voltageMv = num("Voltage")
    b.instantMa = num("InstantAmperage") ?? num("Amperage")
    b.tempCC = num("Temperature")
    b.netMw = num("PianoNetPowerMW")
    b.inputMw = num("InputMW")
    b.ibusMa = num("IBUS")
    b.vbusMv = num("VBUS")
    b.pct = num("CurrentCapacity")
    b.external = flag("ExternalConnected")
    b.charging = flag("IsCharging")
    b.path = str("ChargePathName") ?? str("PianoChargePathName")
    return b
  }
}

/* ---- the live sampler ------------------------------------------------------------------------- */

enum MonitorRead {
  static func sysctlString(_ name: String) -> String? {
    var len = 0
    if sysctlbyname(name, nil, &len, nil, 0) != 0 || len == 0 { return nil }
    var buf = [UInt8](repeating: 0, count: len)
    if sysctlbyname(name, &buf, &len, nil, 0) != 0 { return nil }
    return String(decoding: buf.prefix(while: { $0 != 0 }), as: UTF8.self)
  }
  static func sysctlInt(_ name: String) -> Int? {
    var v: Int32 = 0
    var len = MemoryLayout<Int32>.size
    guard sysctlbyname(name, &v, &len, nil, 0) == 0 else { return nil }
    return Int(v)
  }

  private static func dict(_ entry: io_registry_entry_t) -> [String: Any]? {
    var props: Unmanaged<CFMutableDictionary>?
    guard IORegistryEntryCreateCFProperties(entry, &props, kCFAllocatorDefault, 0) == kIOReturnSuccess,
          let d = props?.takeRetainedValue() as? [String: Any] else { return nil }
    return d
  }

  static func battery() -> BatteryState {
    var b = BatteryState()
    var it: io_iterator_t = 0
    guard IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("AppleSmartBattery"), &it) == kIOReturnSuccess else { return b }
    defer { IOObjectRelease(it) }
    let batt = IOIteratorNext(it)
    if batt == 0 { return b }
    defer { IOObjectRelease(batt) }
    guard let d = dict(batt) else { return b }
    b = BatteryState.fromPowerSource(d)
    var parent: io_registry_entry_t = 0
    guard IORegistryEntryGetParentEntry(batt, kIOServicePlane, &parent) == kIOReturnSuccess else { return b }
    defer { IOObjectRelease(parent) }
    if let last = dict(parent)?["PianoLastCharge"] as? [String: Any] { b.lastCharge = MonitorParse.lastCharge(last) }
    return b
  }

  static func sample() -> Sample {
    var s = Sample()
    if let txt = sysctlString("machdep.piano_cpufreq_state") {
      let c = MonitorParse.cpufreqState(txt)
      s.clusters = c.clusters
      s.skinMC = c.skinMC
      s.chargerMw = c.chargerMw
      s.socPct = c.socPct
      s.battMC = c.battMC
      s.powerState = c.powerState
    }
    if let txt = sysctlString("machdep.piano_gpu_state") { s.gpu = MonitorParse.gpuState(txt) }
    if let txt = sysctlString("machdep.piano_policy") { s.policy = txt }
    s.qual607 = sysctlInt("machdep.piano_gpu_qual607") ?? -1
    let keyboard = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoKeyboard"))
    if keyboard != 0 {
      defer { IOObjectRelease(keyboard) }
      let link = IORegistryEntryCreateCFProperty(keyboard, "piano-keyboard-link" as CFString, kCFAllocatorDefault, 0)
      s.keyboardLinkFailed = link?.takeRetainedValue() as? String == "failed"
    }
    s.battery = battery()
    if s.battery.inputMw != nil, let txt = sysctlString("machdep.piano_power_charge") {
      s.charge = MonitorParse.chargeState(txt)
      s.battery = s.battery.averaged(s.charge)
    }
    return s
  }
}

/* ---- the menu-bar label ----------------------------------------------------------------------- */

struct MenuLabel: Equatable {
  let text: String
  let widthSample: String
  static let fallback = MenuLabel(text: "Piano", widthSample: "Piano")

  static func ghz(_ mhz: Double) -> String {
    mhz >= 1000 ? String(format: "%.1f GHz", mhz / 1000.0) : String(format: "%.0f MHz", mhz)
  }

  static func reading(sample: Sample, cpuMhz: Double?, defaults: UserDefaults, includePower: Bool = true) -> MenuLabel {
    reading(sample: sample, cpuMhz: cpuMhz, includePower: includePower) { defaults.object(forKey: $0) == nil || defaults.bool(forKey: $0) }
  }

  static func reading(sample: Sample, cpuMhz: Double?, includePower: Bool, show: (String) -> Bool) -> MenuLabel {
    var parts: [String] = [], widths: [String] = []
    func append(_ part: String, reserving width: String) {
      parts.append(part)
      widths.append(width)
    }
    if sample.keyboardLinkFailed { append("⌨⚠", reserving: "⌨⚠") }
    if show("showCPU"), let cpuMhz {
      append("CPU \(ghz(cpuMhz))", reserving: "CPU 888 MHz")
    }
    if show("showGPU"), sample.gpu.have {
      append("GPU \(ghz(sample.gpu.mhz))", reserving: "GPU 888 MHz")
    }
    if show("showTemp"), let skin = sample.skinMC {
      append(String(format: "%.0f°C", skin / 1000.0), reserving: "88°C")
    }
    if includePower && show("showPower") { append(sample.battery.menuPower, reserving: "⚡-88.8 W") }
    if parts.isEmpty && includePower { return fallback }
    return MenuLabel(text: parts.joined(separator: " · "), widthSample: widths.joined(separator: " · "))
  }
}

/* ---- history + the model the views observe ---------------------------------------------------- */

struct MonitorSession {
  var displayAwake = true
  var active = true
  var locked = false

  static var current: Self {
    let session = CGSessionCopyCurrentDictionary() as? [String: Any]
    return Self(displayAwake: CGDisplayIsAsleep(CGMainDisplayID()) == 0,
                active: session?[kCGSessionOnConsoleKey as String] as? Bool ?? true,
                locked: session?["CGSSessionScreenIsLocked"] as? Bool ?? false)
  }
}

struct HistoryPoint {
  let time: ContinuousClock.Instant
  let cpuMhz: Double
  let gpuMhz: Double
  let skinC: Double
  let watts: Double?
}

@MainActor
@Observable
final class MonitorModel {
  static let historyDuration: Duration = .seconds(300)
  static let screenLocked = Notification.Name("com.apple.screenIsLocked")
  static let screenUnlocked = Notification.Name("com.apple.screenIsUnlocked")

  private(set) var label = MenuLabel.fallback
  var labelText: String { label.text }
  private(set) var sample = Sample()
  private(set) var history: [HistoryPoint] = []
  private(set) var powerSettings = PowerSettingsSnapshot()
  var chargeLimit: Bool { powerSettings.chargeLimit }
  var chargeLimitAvailable: Bool { powerSettings.ok }

  private let defaults: UserDefaults
  private let readSample: () -> Sample
  private let readSettings: () -> PowerSettingsSnapshot
  private let writeSetting: (String, String) -> PowerSettingsSnapshot
  private let writeSlowly: (String, String) async -> PowerSettingsSnapshot
  @ObservationIgnored private var closedInterval: TimeInterval
  @ObservationIgnored var onSample: (() -> Void)?

  func setClosedInterval(_ seconds: TimeInterval) {
    closedInterval = seconds
    updateTimer()
  }
  @ObservationIgnored private var session: MonitorSession
  @ObservationIgnored private var popoverOpen = false
  @ObservationIgnored private var timer: Timer?
  @ObservationIgnored private var observers: [(NotificationCenter, NSObjectProtocol)] = []

  var samplingInterval: TimeInterval? { timer?.timeInterval }

  init(defaults: UserDefaults = .standard, readSample: @escaping () -> Sample = MonitorRead.sample,
       readSettings: @escaping () -> PowerSettingsSnapshot = BootFlagClient.readPowerSettings,
       writeSetting: @escaping (String, String) -> PowerSettingsSnapshot = BootFlagClient.setPowerSetting,
       writeSlowly: @escaping (String, String) async -> PowerSettingsSnapshot = { key, value in
         await Task.detached { BootFlagClient.setPowerSetting(key: key, value: value) }.value
       },
       session: MonitorSession = .current, workspace: NotificationCenter = NSWorkspace.shared.notificationCenter,
       lockNotifications: NotificationCenter = DistributedNotificationCenter.default()) {
    self.defaults = defaults
    self.readSample = readSample
    self.readSettings = readSettings
    self.writeSetting = writeSetting
    self.writeSlowly = writeSlowly
    self.session = session
    let configured = defaults.double(forKey: "closedPollIntervalSeconds")
    closedInterval = configured.isFinite && configured >= 1 ? configured : 5

    observe(NSWorkspace.screensDidSleepNotification, in: workspace, field: \.displayAwake, value: false)
    observe(NSWorkspace.screensDidWakeNotification, in: workspace, field: \.displayAwake, value: true)
    observe(NSWorkspace.sessionDidResignActiveNotification, in: workspace, field: \.active, value: false)
    observe(NSWorkspace.sessionDidBecomeActiveNotification, in: workspace, field: \.active, value: true)
    observe(Self.screenLocked, in: lockNotifications, field: \.locked, value: true)
    observe(Self.screenUnlocked, in: lockNotifications, field: \.locked, value: false)
    updateTimer()
  }

  deinit {
    timer?.invalidate()
    for (center, observer) in observers { center.removeObserver(observer) }
  }

  private func observe(_ name: Notification.Name, in center: NotificationCenter,
                       field: WritableKeyPath<MonitorSession, Bool> & Sendable, value: Bool) {
    let observer = center.addObserver(forName: name, object: nil, queue: .main) { [weak self] _ in
      MainActor.assumeIsolated {
        guard let self else { return }
        self.session[keyPath: field] = value
        self.updateTimer()
      }
    }
    observers.append((center, observer))
  }

  func setPopoverOpen(_ open: Bool) {
    guard popoverOpen != open else { return }
    popoverOpen = open
    updateTimer(sampleImmediately: open)
  }

  private func updateTimer(sampleImmediately: Bool = false) {
    let canSample = session.displayAwake && session.active && !session.locked
    guard canSample else {
      let wasRunning = timer != nil
      timer?.invalidate()
      timer = nil
      if wasRunning { onSample?() }
      return
    }

    let wasPaused = timer == nil
    let interval = popoverOpen ? 1 : closedInterval
    if samplingInterval != interval {
      timer?.invalidate()
      let next = Timer(fire: Date(timeIntervalSinceNow: interval), interval: interval, repeats: true) { [weak self] _ in
        MainActor.assumeIsolated { self?.tick() }
      }
      next.tolerance = interval / 5
      timer = next
      RunLoop.main.add(next, forMode: .common)
    }
    if wasPaused || sampleImmediately {
      tick()
    }
  }

  func refreshPowerSettings() {
    powerSettings = readSettings()
  }

  func refreshChargeLimit() {
    refreshPowerSettings()
  }

  func setChargeLimit(_ on: Bool) {
    applyPowerSetting(key: "ChargeLimit", value: on ? "on" : "off")
  }

  func setLidSleepOnBattery(_ sleepOnBattery: Bool) {
    applyPowerSetting(key: "LidCloseOnBattery", value: sleepOnBattery ? "sleep" : "displayOff")
  }

  func setPowerKeyDisplayOff(_ displayOff: Bool) {
    applyPowerSetting(key: "PowerKeyShortPress", value: displayOff ? "displayOff" : "sleep")
  }

  func setAutoBrightness(_ enabled: Bool) {
    applyPowerSetting(key: "AutomaticBrightness", value: enabled ? "on" : "off")
  }

  func setAutoDeepSleep(_ enabled: Bool) {
    applyPowerSetting(key: "AutoDeepSleepOnDisplayOff", value: enabled ? "on" : "off")
  }

  /// The boot menu is written for it, which takes a second or more: nil, or why it was not.
  func setDynamicIsland(_ on: Bool) async -> String? {
    let reply = await writeSlowly("DynamicIsland", on ? "on" : "off")
    guard reply.ok else { return reply.error }
    powerSettings = reply
    return nil
  }

  private func applyPowerSetting(key: String, value: String) {
    let reply = writeSetting(key, value)
    if reply.ok {
      powerSettings = reply
    } else {
      powerSettings.error = reply.error.isEmpty ? "请求未完成" : reply.error
    }
  }

  private func tick() {
    let s = readSample()
    let cpuMhz = s.clusters.compactMap(\.nowMhz).max()
    let next = MenuLabel.reading(sample: s, cpuMhz: cpuMhz, defaults: defaults)
    if next != label { label = next }
    sample = s
    let now = ContinuousClock.now
    let cutoff = now - Self.historyDuration
    let expired = history.prefix(while: { $0.time < cutoff }).count
    if expired > 0 { history.removeFirst(expired) }
    let last = history.last
    history.append(HistoryPoint(time: now, cpuMhz: cpuMhz ?? last?.cpuMhz ?? 0,
                                gpuMhz: s.gpu.have ? s.gpu.mhz : last?.gpuMhz ?? 0,
                                skinC: s.skinMC.map { $0 / 1000 } ?? last?.skinC ?? 0,
                                watts: s.battery.sysWatts))
    onSample?()
  }
}

/* ---- the OS switch's boot flag (firmware/selector/bootflag.h) through the piano-power-settings daemon ---- */

struct PowerSettingsSnapshot: Equatable, Sendable {
  var ok = false
  var error = ""
  var kernelOk = false
  var lidSleepOnBattery = true
  var powerKeyDisplayOff = true
  var autoBrightness = true
  var chargeLimit = false
  var autoDeepSleep = true
  var dynamicIsland: Bool?        // nil: a daemon without it
  var backlightRequested: Int = -1
  var displayOffRequests: UInt64 = 0
  var displayOffServed: Int64 = -1
}

struct BootFlagReply {
  var ok = false
  var error = ""
  var bootflag = -1        // machdep.piano_bootflag raw byte (-1 unreadable or daemon absent), or the byte after a successful write
  var bfstatus = 0         // the daemon's ps_bootflag_status for a write (0 = ok; also for a read)
}

enum BootFlagClient {
  static let service = "com.unixnu.piano.power-settings"

  static func request(op: String, value: String?) -> BootFlagReply {
    requestWithKey(op: op, key: nil, value: value)
  }

  static func requestWithKey(op: String, key: String?, value: String?) -> BootFlagReply {
    var r = BootFlagReply()
    let c = xpc_connection_create_mach_service(service, nil, 0)
    xpc_connection_set_event_handler(c) { _ in }
    xpc_connection_resume(c)
    let m = xpc_dictionary_create(nil, nil, 0)
    xpc_dictionary_set_string(m, "op", op)
    if let key = key { xpc_dictionary_set_string(m, "key", key) }
    if let value = value { xpc_dictionary_set_string(m, "value", value) }
    let a = xpc_connection_send_message_with_reply_sync(c, m)
    if xpc_get_type(a) == XPC_TYPE_DICTIONARY {
      r.ok = xpc_dictionary_get_bool(a, "ok")
      if let e = xpc_dictionary_get_string(a, "error") { r.error = String(cString: e) }
      r.bootflag = xpc_dictionary_get_value(a, "bootflag") != nil ? Int(xpc_dictionary_get_int64(a, "bootflag")) : -1
      r.bfstatus = Int(xpc_dictionary_get_int64(a, "bfstatus"))
    } else if xpc_get_type(a) == XPC_TYPE_ERROR {
      r.ok = false
      r.error = a === XPC_ERROR_CONNECTION_INVALID
        ? "the piano-power-settings daemon is not running" : "the piano-power-settings daemon did not answer"
    }
    xpc_connection_cancel(c)
    return r
  }

  static func read() -> BootFlagReply { request(op: "bootflag", value: nil) }   // the daemon does the root-only byte read
  static func write(_ req: Int) -> BootFlagReply { request(op: "bootflag-set", value: String(req)) }   // a whitelisted request

  static func update() -> BootFlagReply { request(op: "update", value: nil) }   // piano-update install, as root
  static func stageUpdate(version: String? = nil, keepShared: Bool? = nil) -> BootFlagReply {
    let key = keepShared.map { $0 ? "keep-shared" : "merge-shared" }
    return requestWithKey(op: "stage-update", key: key, value: version)
  }

  static func parsePowerSettings(_ a: xpc_object_t) -> PowerSettingsSnapshot {
    var s = PowerSettingsSnapshot()
    if xpc_get_type(a) == XPC_TYPE_DICTIONARY {
      s.ok = xpc_dictionary_get_bool(a, "ok")
      if let e = xpc_dictionary_get_string(a, "error") { s.error = String(cString: e) }
      if s.ok {
        s.kernelOk = xpc_dictionary_get_bool(a, "kernel")
        if let v = xpc_dictionary_get_string(a, "LidCloseOnBattery") {
          s.lidSleepOnBattery = String(cString: v) != "displayOff"
        }
        if let v = xpc_dictionary_get_string(a, "PowerKeyShortPress") {
          s.powerKeyDisplayOff = String(cString: v) != "sleep"
        }
        if let v = xpc_dictionary_get_string(a, "AutomaticBrightness") {
          s.autoBrightness = String(cString: v) != "off"
        }
        if let v = xpc_dictionary_get_string(a, "ChargeLimit") {
          s.chargeLimit = String(cString: v) == "on"
        }
        if let v = xpc_dictionary_get_string(a, "AutoDeepSleepOnDisplayOff") {
          s.autoDeepSleep = String(cString: v) != "off"
        }
        s.dynamicIsland = xpc_dictionary_get_string(a, "DynamicIsland").map { String(cString: $0) == "on" }
        s.backlightRequested = xpc_dictionary_get_value(a, "backlight") != nil
          ? Int(xpc_dictionary_get_int64(a, "backlight")) : -1
        s.displayOffRequests = xpc_dictionary_get_uint64(a, "requests")
        s.displayOffServed = xpc_dictionary_get_int64(a, "served")
      }
    } else if xpc_get_type(a) == XPC_TYPE_ERROR {
      s.ok = false
      s.error = a === XPC_ERROR_CONNECTION_INVALID
        ? "piano-power-settings 未运行" : "piano-power-settings 未响应"
    } else {
      s.error = "piano-power-settings 未响应"
    }
    return s
  }

  static func readPowerSettings() -> PowerSettingsSnapshot {
    let c = xpc_connection_create_mach_service(service, nil, 0)
    xpc_connection_set_event_handler(c) { _ in }
    xpc_connection_resume(c)
    let m = xpc_dictionary_create(nil, nil, 0)
    xpc_dictionary_set_string(m, "op", "get")
    let a = xpc_connection_send_message_with_reply_sync(c, m)
    let s = parsePowerSettings(a)
    xpc_connection_cancel(c)
    return s
  }

  static func setPowerSetting(key: String, value: String) -> PowerSettingsSnapshot {
    let c = xpc_connection_create_mach_service(service, nil, 0)
    xpc_connection_set_event_handler(c) { _ in }
    xpc_connection_resume(c)
    let m = xpc_dictionary_create(nil, nil, 0)
    xpc_dictionary_set_string(m, "op", "set")
    xpc_dictionary_set_string(m, "key", key)
    xpc_dictionary_set_string(m, "value", value)
    let a = xpc_connection_send_message_with_reply_sync(c, m)
    let s = parsePowerSettings(a)
    xpc_connection_cancel(c)
    return s
  }

  static func readChargeLimit() -> (ok: Bool, on: Bool) {
    let s = readPowerSettings()
    return (s.ok, s.chargeLimit)
  }

  static func setChargeLimit(_ on: Bool) -> (ok: Bool, error: String) {
    let s = setPowerSetting(key: "ChargeLimit", value: on ? "on" : "off")
    return (s.ok, s.error)
  }

  // the restart goes through the root daemon: /sbin/shutdown -r now as a user exits 1 (owner 2026-12-13, "shutdown status 1")
  static func shutdownNow() -> Int32 {
    let r = request(op: "restart", value: nil)
    return r.ok ? 0 : 1
  }
}

// What /usr/local/bin/piano-update says (docs/tablet-update.md). It answers without root; the update itself goes through the daemon.
struct UpdateState: Equatable, Sendable {
  var available: String?     // "VERSION SUBJECT" of a newer version on the home server
  var failure: String?       // how the last update ended, when it did not work

  init(check: String = "", status: String = "") {
    func rest(_ text: String, _ head: String) -> String? {
      text.split(separator: "\n").first { $0.hasPrefix(head) }.map { String($0.dropFirst(head.count)) }
    }
    available = rest(check, "available: ")
    failure = rest(status, "last update: ").flatMap { $0 == "done" ? nil : $0 }
  }

  static func read() -> UpdateState { UpdateState(check: run("check"), status: run("status")) }

  private static func run(_ command: String) -> String {
    let p = Process(), out = Pipe()
    p.executableURL = URL(fileURLWithPath: "/usr/local/bin/piano-update")
    p.arguments = [command]
    p.standardOutput = out
    p.standardError = FileHandle.nullDevice
    guard (try? p.run()) != nil else { return "" }
    let data = out.fileHandleForReading.readDataToEndOfFile()
    p.waitUntilExit()
    return String(decoding: data, as: UTF8.self)
  }
}

// The boot flag byte decoded into what starts next, mirroring bootflag.h (v2 encode, the v1 0xA0 family still honoured as input).
// once is a pending one-shot target or nil; def the persistent default. Android is HyperOS on this tablet.
enum BootFlag {
  static let macos = "macOS", android = "HyperOS", ubuntu = "Ubuntu", maint = "安装与更新"
  static let reqOnceMaint = 11

  static func decode(_ byte: Int) -> (ours: Bool, once: String?, def: String) {
    if byte < 0 { return (false, nil, macos) }   // unreadable
    let v = byte & 0xFF
    if (v & 0xF0) == 0xE0 {   // v2 family: bits 1:0 ONCE, bits 3:2 DEFAULT (0 default macOS, 3 Windows reserved -> macOS)
      let of = v & 3, df = (v >> 2) & 3
      let once = of == 1 ? android : of == 2 ? macos : of == 3 ? ubuntu : nil
      return (true, once, df == 1 ? android : df == 2 ? ubuntu : macos)
    }
    if (v & 0xF3) == 0xB0 {   // once maintenance (0xB0 | def << 2) -> maint-linux
      let df = (v >> 2) & 3
      return (true, maint, df == 1 ? android : df == 2 ? ubuntu : macos)
    }
    if (v & 0xF8) == 0xA0 && (v & 3) != 3 {   // v1 family, ours (0xA3 / 0xA7 both ONCE bits: foreign)
      let once = (v & 1) != 0 ? android : (v & 2) != 0 ? macos : nil
      return (true, once, (v & 4) != 0 ? android : macos)
    }
    if v == 0 { return (true, nil, macos) }   // the baseline: nothing pending, default macOS
    return (false, nil, macos)                // another writer owns it
  }

  // the Chinese hint for a refused request (the monitor's error surface); the daemon's status enum values (ps_bootflag_status)
  static func errorText(_ status: Int) -> String {
    switch status {
    case 1: return "Windows（once-/default-Windows）为后续功能预留，暂未提供。"
    case 2: return "未知的启动标志请求（应为 1..8）。"
    case 3: return "需要在启动参数加 piano-bootflag-write=1（当前为 0，内核拒绝写入）。"
    case 4: return "启动标志由其他写入者占用，我们改不了。"
    case 5: return "启动标志写入失败。"
    case 6: return "读不到启动标志（PianoDwc3 未加载或版本过旧）。"
    default: return "启动请求未完成。"
    }
  }
}

/* ---- the selftest against the captured fixture files ------------------------------------------ */

enum MonitorSelfTest {
  @MainActor static func run(fixtures: String) -> Int {
    var fail = 0
    func read(_ name: String) -> String? {
      guard let d = FileManager.default.contents(atPath: fixtures + "/" + name) else { return nil }
      return String(decoding: d, as: UTF8.self)
    }
    func expect(_ ok: Bool, _ what: String) {
      print("\(ok ? "PASS" : "FAIL") \(what)")
      if !ok { fail += 1 }
    }

    let last = MonitorParse.lastCharge([
      "Completion": 2, "DurationMS": 47300, "Samples": 4, "Protocol": "PPS pump",
      "PeakMW": 17600, "PeakNetBatteryMW": 9200, "Path": 3, "PathReason": 9,
      "PPSMinMV": 3300, "PPSMaxMV": 11000, "PPSLimitMA": 3000, "PPSMV": 8800, "PPSMA": 2000,
      "SourcePDOs": Data([0x2c, 0x91, 1, 0, 0x3c, 0x21, 0xdc, 0xc0])])
    expect(last.contains("#2 · 47300 ms · PPS") && last.contains("PPS pump · 4 samples"), "history identity")
    expect(last.contains("17.60 W · net 9.20 W") && last.contains("Pump backoff"), "history peaks and reason")
    expect(last.contains("3300–11000 mV · 3000 mA") && last.contains("8800 mV · 2000 mA"), "history grant and ACK")
    expect(last.contains("0001912c c0dc213c"), "history PDO order")
    expect(MonitorParse.lastCharge(["PeakMW": 2500]).contains("2.50 W · net –"), "history without gauges")
    let held = BatteryState.fromPowerSource([
      "TelemetryValid": true, "ExternalConnected": false, "AppleRawExternalConnected": true, "IsCharging": false, "AvgTimeToFull": 65535,
      "PianoChargeLimitEnabled": true, "PianoChargeStop": 85, "ChargerData": ["NotChargingReason": 1 << 24],
      "PowerTelemetryData": ["SystemPowerIn": 0, "SystemLoad": 4000, "BatteryPower": -4000],
      "AdapterDetails": ["Description": "PD PPS", "Watts": 45],
      "BatteryData": ["CycleCount": 0, "DesignCapacity": 9200, "NominalChargeCapacity": 8740]])
    expect(held.inputMw == 0 && held.sysWatts == 4 && held.netMw == -4000, "measured zero input and signed pack")
    expect(held.path == "PD PPS" && held.held && held.limitPct == 85 && held.minutes == nil, "charge hold")
    expect(held.cycles == 0 && held.healthPct == 95, "bank health")
    expect(BatteryState.fromPowerSource(["TelemetryValid": false]).sysWatts == nil, "invalid sample")

    if let txt = read("cpufreq-sample1.txt") {
      let c = MonitorParse.cpufreqState(txt)
      expect(c.clusters.count == 2, "cpufreq: two clusters")
      expect(c.clusters.first?.nowMhz == 1996, "cpufreq: c0 now 1996")
      expect(c.clusters.last?.nowMhz == 3072, "cpufreq: c1 now 3072")
      expect(c.clusters.first?.limitMhz == 3532, "cpufreq: c0 limit 3532")
      expect(c.skinMC == 42890, "cpufreq: skin 42890 mC")
      expect(c.chargerMw == 7086, "cpufreq: charger 7086 mW")
      expect(c.socPct == 60 && c.battMC == 40900 && c.battValid, "cpufreq: soc/batt_mC")
      expect(c.powerState == "ac-strong", "cpufreq: power_state ac-strong")
    } else { fail += 1; print("FAIL cpufreq fixture missing") }

    if let txt = read("gpu-sample1.txt") {
      let g = MonitorParse.gpuState(txt)
      expect(g.have && g.mhz == 222 && g.lvl == 2, "gpu: mhz 222 lvl 2")
      expect(g.capMhz == 1050 && g.why == "demand", "gpu: cap 1050 why demand")
      expect(g.rawDC == 722 && g.filtDC == 736, "gpu: deci-C temps")
    } else { fail += 1; print("FAIL gpu fixture missing") }

    if let txt = read("ireg-s1.txt") {
      let b = MonitorParse.ioregBattery(txt)
      expect(b.voltageMv == 3973, "ireg s1: voltage 3973")
      expect(b.instantMa == -1090, "ireg s1: instant -1090 (u64 wrap)")
      expect(b.inputMw == 7069 && b.ibusMa == 1494 && b.vbusMv == 4732, "ireg s1: PianoCharge keys")
      expect(b.path == "USB 5 V", "ireg s1: path USB 5 V")
      expect(b.tempCC == 4140, "ireg s1: temperature 41.40 C")
      expect(b.charging == false && b.external == true, "ireg s1: flags")
      expect(abs((b.watts ?? 0) + 4.33037) < 0.001, "ireg s1: watts -4.33")
      expect(abs((b.sysWatts ?? 0) - 11.39937) < 0.001, "ireg s1: sys ~11.40 W")
    } else { fail += 1; print("FAIL ireg-s1 fixture missing") }

    if let txt = read("ireg-s5.txt") {
      let b = MonitorParse.ioregBattery(txt)
      expect(b.inputMw == 8400 && b.netMw == 5200, "ireg s5: input 8400, net 5200 (+ charging)")
      expect(b.instantMa == 1182 && b.charging == true && b.pct == 70, "ireg s5: +1182 mA charging, 70 %")
      expect(abs((b.watts ?? 0) - 5.2008) < 0.001, "ireg s5: watts +5.20 (4400 mV x 1182 mA)")
      expect(abs((b.sysWatts ?? 0) - 3.2) < 0.001, "ireg s5: sys 8.4 in - 5.2 chg = 3.2 W")
    } else { fail += 1; print("FAIL ireg-s5 fixture missing") }

    let powerCases = [
      ("power-charging.txt", "⚡+31.2 W", "40.5 W · VBUS 9000 mV · IBUS 4500 mA · PD buck",
       "+31.2 W · 4.100 V · +7500 mA · charging · 65%", "9.3 W"),
      ("power-weak-charger.txt", "⚡-8.0 W", "0.4 W · VBUS 5000 mV · IBUS 80 mA · USB 5 V",
       "-8.0 W · 4.000 V · -2010 mA · discharging · 60%", "8.4 W"),
      ("power-on-battery.txt", "-8.4 W", "- · VBUS - · IBUS - · -",
       "-8.4 W · 4.000 V · -2100 mA · discharging · -", "8.4 W"),
      ("power-missing-input.txt", "⚡-7.9 W", "- · VBUS 5000 mV · IBUS 80 mA · -",
       "-7.9 W · - · - · discharging · -", "-"),
    ]
    let labelDefaults = UserDefaults(suiteName: "com.unixnu.piano-monitor.selftest.\(UUID())")!
    for (file, menu, input, battery, system) in powerCases {
      guard let txt = read(file) else { expect(false, "\(file) missing"); continue }
      let b = MonitorParse.ioregBattery(txt)
      expect(MenuLabel.reading(sample: Sample(battery: b), cpuMhz: nil, defaults: labelDefaults).text == menu, "\(file) menu \(menu)")
      expect(b.inputDetail == input, "\(file) input \(input)")
      expect(b.batteryDetail == battery, "\(file) battery \(battery)")
      expect(b.systemDetail == system, "\(file) system \(system)")
    }
    let partial = BatteryState(voltageMv: 4000, inputMw: 400, external: true)
    expect(partial.menuPower == "⚡-" && partial.sysWatts == nil, "missing current and net leave pack and system unknown")
    expect(BatteryState(netMw: -8000).sysWatts == nil, "unknown attachment cannot supply zero input")
    let idle = BatteryState(netMw: 0, inputMw: 0, external: true)
    expect(idle.menuPower == "⚡0.0 W" && idle.batteryDetail.contains("idle") && idle.systemDetail == "0.0 W",
           "measured zero power remains visible")

    if let txt = read("truncated-dtab.txt") {
      let c = MonitorParse.cpufreqState(txt)
      expect(c.clusters.first?.nowMhz == 2745 && c.clusters.first?.ceilMhz == 2745,
             "truncated: fields before the cut survive")
      expect(c.clusters.first?.perfcapMhz == nil, "truncated: the cut field is absent")
    } else { fail += 1; print("FAIL truncated fixture missing") }

    let none = MonitorParse.gpuState("none (the fullopp guard has not reported yet)")
    expect(!none.have, "gpu: the none line is have=false")

    let empty = MonitorParse.cpufreqState("")
    expect(empty.clusters.isEmpty && empty.skinMC == nil, "garbled: empty line parses to nothing")

    // the OS switch's boot flag decode (bootflag.h's baseline, v2 family, the v1 family still honoured, foreign bytes)
    expect(BootFlag.decode(0x00).ours && BootFlag.decode(0x00).once == nil && BootFlag.decode(0x00).def == BootFlag.macos,
           "bootflag: 0x00 baseline, default macOS, nothing pending")
    expect(BootFlag.decode(0xE1).once == BootFlag.android && BootFlag.decode(0xE1).def == BootFlag.macos,
           "bootflag: 0xE1 once Android, default macOS")
    expect(BootFlag.decode(0xE4).once == nil && BootFlag.decode(0xE4).def == BootFlag.android,
           "bootflag: 0xE4 default Android, no once")
    expect(BootFlag.decode(0xEA).once == BootFlag.macos && BootFlag.decode(0xEA).def == BootFlag.ubuntu,
           "bootflag: 0xEA once macOS, default Ubuntu")
    expect(BootFlag.decode(0xE3).once == BootFlag.ubuntu && BootFlag.decode(0xE3).def == BootFlag.macos,
           "bootflag: 0xE3 once Ubuntu")
    expect(BootFlag.decode(0xEF).once == BootFlag.ubuntu && BootFlag.decode(0xEF).def == BootFlag.macos,
           "bootflag: 0xEF Windows default reserved -> macOS")
    expect(BootFlag.decode(0xA5).ours && BootFlag.decode(0xA5).once == BootFlag.android && BootFlag.decode(0xA5).def == BootFlag.android,
           "bootflag: v1 0xA5 once+default Android still honoured")
    expect(BootFlag.decode(0xB0).ours && BootFlag.decode(0xB0).once == BootFlag.maint && BootFlag.decode(0xB0).def == BootFlag.macos,
           "bootflag: 0xB0 once maintenance, default macOS")
    expect(BootFlag.decode(0xB4).ours && BootFlag.decode(0xB4).once == BootFlag.maint && BootFlag.decode(0xB4).def == BootFlag.android,
           "bootflag: 0xB4 once maintenance, default Android")
    expect(BootFlag.decode(0xB8).ours && BootFlag.decode(0xB8).once == BootFlag.maint && BootFlag.decode(0xB8).def == BootFlag.ubuntu,
           "bootflag: 0xB8 once maintenance, default Ubuntu")
    expect(!BootFlag.decode(0xB1).ours && !BootFlag.decode(0xA3).ours && !BootFlag.decode(0x55).ours && !BootFlag.decode(-1).ours,
           "bootflag: 0xB1 / 0xA3 / 0x55 / -1 foreign or unreadable")
    expect(UpdateState(check: "available: 6ff31f3f6-a7bc97 a subject\n", status: "running: x\nlast update: done\n")
             == UpdateState(check: "available: 6ff31f3f6-a7bc97 a subject"),
           "update: a newer version is offered, a finished update is no failure")
    expect(UpdateState(check: "up to date: 6ff31f3f6-a7bc97").available == nil
             && UpdateState(status: "last update: no Wi-Fi").failure == "no Wi-Fi",
           "update: nothing newer; the reason of a failed one")
    expect(BootFlag.errorText(3).contains("piano-bootflag-write=1") && BootFlag.errorText(1).contains("Windows"),
           "bootflag: the refused hints name piano-bootflag-write and the Windows reserved note")

    if let cpu = read("cpufreq-sample1.txt"), let gpu = read("gpu-sample1.txt"), let battery = read("ireg-s1.txt") {
      let c = MonitorParse.cpufreqState(cpu)
      testSampling(Sample(clusters: c.clusters, skinMC: c.skinMC,
                          gpu: MonitorParse.gpuState(gpu), battery: MonitorParse.ioregBattery(battery)),
                   expect: expect)
    }

    print(fail == 0 ? "selftest pass: 0 failures" : "SELFTEST FAIL: \(fail) failures")
    return fail
  }

  @MainActor private static func testMenuWidth(_ initial: Sample, defaults: UserDefaults,
                                               expect: (Bool, String) -> Void) {
    let low = MenuLabel.reading(sample: initial, cpuMhz: 384, defaults: defaults)
    var changed = initial
    changed.gpu.mhz = 1100
    changed.skinMC = 51000
    changed.battery.external = true
    changed.battery.netMw = 21400
    let high = MenuLabel.reading(sample: changed, cpuMhz: 3532, defaults: defaults)
    expect(low.text != high.text && high.text == "CPU 3.5 GHz · GPU 1.1 GHz · 51°C · ⚡+21.4 W",
           "status: new frequencies, temperature and signed power reach the label")
    // The panel's bar reserves the width of widthSample.
    expect(low.widthSample == high.widthSample && !low.widthSample.isEmpty,
           "status: changing digits, units and sign preserves the menu item extent")
    changed.keyboardLinkFailed = true
    let warning = MenuLabel.reading(sample: changed, cpuMhz: 3532, defaults: defaults)
    expect(warning.widthSample.hasSuffix(" · " + high.widthSample) && warning.text.hasPrefix("⌨⚠ · "),
           "status: reserve the cover warning when present")
    defaults.set(false, forKey: "showGPU")
    defer { defaults.removeObject(forKey: "showGPU") }
    let cpu = MenuLabel.reading(sample: initial, cpuMhz: 384, defaults: defaults)
    expect(!cpu.text.contains("GPU") && cpu.widthSample.count < low.widthSample.count,
           "status: hiding a field releases its space")
  }

  @MainActor private static func testSampling(_ initialSample: Sample, expect: (Bool, String) -> Void) {
    let suite = "com.unixnu.piano-monitor.selftest.\(UUID())"
    guard let defaults = UserDefaults(suiteName: suite) else {
      expect(false, "sampling: create test defaults")
      return
    }
    defer { defaults.removePersistentDomain(forName: suite) }
    let workspace = NotificationCenter()
    let lock = NotificationCenter()
    testMenuWidth(initialSample, defaults: defaults, expect: expect)
    var reading = initialSample
    var reads = 0
    let model = MonitorModel(defaults: defaults, readSample: {
      reads += 1
      return reading
    }, session: MonitorSession(), workspace: workspace, lockNotifications: lock)
    let fullLabel = "CPU 3.1 GHz · GPU 222 MHz · 43°C · ⚡-4.3 W"
    expect(reads == 1 && model.labelText == fullLabel, "sampling: app starts with a label before opening any popover")
    expect(model.samplingInterval == 5, "sampling: default closed cadence is 5 s")

    var failedLink = initialSample
    failedLink.keyboardLinkFailed = true
    expect(MenuLabel.reading(sample: failedLink, cpuMhz: 3100, defaults: defaults).text == "⌨⚠ · " + fullLabel,
           "failed pogo link is visible with the popover closed")
    let labelChanged = OSAllocatedUnfairLock(initialState: false)
    withObservationTracking {
      _ = model.labelText
    } onChange: {
      labelChanged.withLock { $0 = true }
    }
    reading.clusters[1].nowMhz = 3080
    RunLoop.main.run(until: Date(timeIntervalSinceNow: 6.3))
    expect(reads >= 2 && model.sample.clusters[1].nowMhz == 3080,
           "sampling: closed timer reads a new sample with no popover")
    expect(!labelChanged.withLock { $0 } && model.labelText == fullLabel,
           "sampling: equal formatted label does not notify observers")

    let beforeOpen = reads
    model.setPopoverOpen(true)
    expect(reads == beforeOpen + 1 && model.samplingInterval == 1, "sampling: opening samples immediately and sets 1 s")
    reading.gpu = GpuState()
    RunLoop.main.run(until: Date(timeIntervalSinceNow: 1.6))
    let partialLabel = "CPU 3.1 GHz · 43°C · ⚡-4.3 W"
    expect(reads > beforeOpen + 1 && !model.sample.gpu.have, "sampling: open timer updates popover data")
    expect(labelChanged.withLock { $0 } && model.labelText == partialLabel,
           "sampling: missing GPU drops only the GPU segment and notifies observers")

    let beforeClose = reads
    model.setPopoverOpen(false)
    expect(reads == beforeClose && model.samplingInterval == 5, "sampling: closing returns to 5 s without an extra sample")
    model.setPopoverOpen(true)
    let beforeSleep = reads
    workspace.post(name: NSWorkspace.screensDidSleepNotification, object: nil)
    expect(model.samplingInterval == nil, "sampling: display sleep cancels the open timer")
    RunLoop.main.run(until: Date(timeIntervalSinceNow: 1.4))
    expect(reads == beforeSleep, "sampling: sleeping display reads no samples")
    model.setPopoverOpen(false)
    expect(model.samplingInterval == nil, "sampling: closing while asleep keeps polling paused")
    workspace.post(name: NSWorkspace.screensDidWakeNotification, object: nil)
    expect(reads == beforeSleep + 1 && model.samplingInterval == 5,
           "sampling: wake samples immediately at the closed cadence")
    workspace.post(name: NSWorkspace.screensDidWakeNotification, object: nil)
    expect(reads == beforeSleep + 1, "sampling: duplicate wake leaves the existing timer alone")

    lock.post(name: MonitorModel.screenLocked, object: nil)
    expect(model.samplingInterval == nil, "sampling: locking an awake display cancels polling")
    workspace.post(name: NSWorkspace.sessionDidResignActiveNotification, object: nil)
    lock.post(name: MonitorModel.screenUnlocked, object: nil)
    expect(reads == beforeSleep + 1 && model.samplingInterval == nil,
           "sampling: unlock while session is inactive keeps polling paused")
    reading = Sample()
    workspace.post(name: NSWorkspace.sessionDidBecomeActiveNotification, object: nil)
    expect(reads == beforeSleep + 2 && model.labelText == "-" && model.samplingInterval == 5,
           "sampling: active session resumes immediately and marks missing power")
    expect(model.history.last?.watts == nil, "sampling: a missing system reading leaves a gap in its graph")

    defaults.set(2.5, forKey: "closedPollIntervalSeconds")
    let beforeLockedLaunch = reads
    let lockedLaunch = MonitorModel(defaults: defaults, readSample: {
      reads += 1
      return initialSample
    }, session: MonitorSession(locked: true), workspace: NotificationCenter(), lockNotifications: lock)
    expect(reads == beforeLockedLaunch && lockedLaunch.samplingInterval == nil,
           "sampling: launch while locked neither samples nor schedules a timer")
    lock.post(name: MonitorModel.screenUnlocked, object: nil)
    expect(reads == beforeLockedLaunch + 1 && lockedLaunch.samplingInterval == 2.5 && lockedLaunch.labelText == fullLabel,
           "sampling: unlock samples immediately and honors the configured closed cadence")
  }
}
