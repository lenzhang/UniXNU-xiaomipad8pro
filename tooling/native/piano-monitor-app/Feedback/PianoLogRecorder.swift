// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Origin: GuangYiDing/OPPO-Pad-Mini-macOS-Release c35cf89582a94cb484649b448839ea98672d941d,
// tools/tablet/OPDTouchControl/OPDLogRecorder.swift.
// Changed: Piano's sysctls, counters and previous-boot console; boots are told apart by the boot session, not the clock;
// the bundle is built in memory as one .tar.gz without owner names, inside the inbox's size.
//
// The local flight recorder and the bundle a user may send. Nothing here opens a connection. No stack tool is ever started
// (spindump, sample, sysdiagnose, ktrace), and no input method's log is read.
import Foundation
import IOKit

enum PianoFeedbackCategory: String, CaseIterable, Identifiable {
  case wifi, bluetooth, input, display, audio, power, crash, other
  var id: String { rawValue }

  var title: String {
    switch self {
    case .wifi: PianoL10n.s(en: "Wi-Fi / AirDrop", zh: "Wi-Fi / 隔空投送")
    case .bluetooth: PianoL10n.s(en: "Bluetooth", zh: "蓝牙")
    case .input: PianoL10n.s(en: "Touch / Keyboard / Stylus", zh: "触控 / 键盘 / 手写笔")
    case .display: PianoL10n.s(en: "Picture / Dropped Frames / Rotation", zh: "画面 / 掉帧 / 旋屏")
    case .audio: PianoL10n.s(en: "Sound / Microphone", zh: "音频 / 麦克风")
    case .power: PianoL10n.s(en: "Charging / Battery / Heat", zh: "充电 / 电池 / 发热")
    case .crash: PianoL10n.s(en: "Crash / Restart / Freeze", zh: "崩溃 / 重启 / 卡死")
    case .other: PianoL10n.s(en: "Other", zh: "其他")
    }
  }
}

/// Where the recorder and the collector read and write: the tablet's own places, or a test's.
struct PianoDiagSources {
  var logs = FileManager.default.homeDirectoryForCurrentUser.appendingPathComponent("Library/Logs/PianoMonitor", isDirectory: true)
  var reports = [FileManager.default.homeDirectoryForCurrentUser.appendingPathComponent("Library/Logs/DiagnosticReports", isDirectory: true),
                 URL(fileURLWithPath: "/Library/Logs/DiagnosticReports", isDirectory: true)]
  /// What the previous boot left (pstore): root reads it, so piano-state copies it here once a boot.
  var lastConsole = URL(fileURLWithPath: "/Library/Logs/PianoLastConsole.log")
  /// The last pairings and radio setups of the pen (tooling/native/piano-pen-pair): no address in it.
  var penPair = FileManager.default.homeDirectoryForCurrentUser.appendingPathComponent("Library/Logs/PianoPenPair.log")
  var sysctl: (String) -> String? = PianoDiagSources.readSysctl
  var menuInput: () -> String? = PianoDiagSources.readMenuInput
  var torch: () -> String? = PianoDiagSources.readTorch
  var backlight: () -> String? = PianoDiagSources.readBacklight
  var touchMode: () -> Int32? = PianoDiagSources.readTouchMode
  var hidDevices: () -> String = PianoDiagSources.readHidDevices
  var run: (String, [String], Int, TimeInterval) -> String = PianoDiagSources.runBounded
  var version = PianoDiagSources.releaseVersion()

  static func readSysctl(_ name: String) -> String? {
    var length = 0
    guard sysctlbyname(name, nil, &length, nil, 0) == 0, length > 0 else { return nil }
    length += 4096   // a counter line can grow between the two calls
    var bytes = [UInt8](repeating: 0, count: length)
    guard sysctlbyname(name, &bytes, &length, nil, 0) == 0 else { return nil }
    return String(decoding: bytes.prefix(length).prefix { $0 != 0 }, as: UTF8.self)
  }

  /// What a finger on the glass is now: 0 a touch, 1 a trackpad's finger. A number, which readSysctl cannot tell.
  static func readTouchMode() -> Int32? {
    var mode: Int32 = 0
    var length = MemoryLayout<Int32>.size
    return sysctlbyname(PianoTouchModeBridge.sysctlName, &mode, &length, nil, 0) == 0 && length == MemoryLayout<Int32>.size ? mode : nil
  }

  /// How touch and the cover's keyboard did in the start menu (docs/uefi-keyboard-input-analysis.md). Only this property:
  /// others of /chosen name the tablet.
  static func readMenuInput() -> String? {
    let chosen = IORegistryEntryFromPath(kIOMainPortDefault, "IODeviceTree:/chosen")
    guard chosen != 0 else { return nil }
    defer { IOObjectRelease(chosen) }
    guard let data = IORegistryEntryCreateCFProperty(chosen, "piano-menu" as CFString, kCFAllocatorDefault, 0)?.takeRetainedValue() as? Data else { return nil }
    let text = String(decoding: data.prefix { $0 != 0 }, as: UTF8.self)
    return text.isEmpty ? nil : text
  }

  /// The flashlight: what it does or why it is dark, and the survey of its chip at start. Three properties of PianoTorch, no identifier.
  static func readTorch() -> String? {
    let service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoTorch"))
    guard service != 0 else { return "no PianoTorch service" }
    defer { IOObjectRelease(service) }
    return ["piano-torch-ma", "piano-torch-state", "piano-torch-survey"].map { key in
      "\(key) \(IORegistryEntryCreateCFProperty(service, key as CFString, kCFAllocatorDefault, 0).map { "\($0.takeRetainedValue())" } ?? "-")"
    }.joined(separator: "\n")
  }

  /// Keyboards, trackpads and mice that are not the tablet's own, one line each: the bus, what the device says it is, and what macOS put on it.
  /// A report of a keyboard whose trackpad did nothing could not tell even the bus (W-661).
  static func readHidDevices() -> String {
    var iterator: io_iterator_t = 0
    guard IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOHIDDevice"), &iterator) == KERN_SUCCESS else { return "" }
    defer { IOObjectRelease(iterator) }
    var lines: [String] = []
    while case let device = IOIteratorNext(iterator), device != 0 {
      defer { IOObjectRelease(device) }
      var above: io_iterator_t = 0
      var drivers: [String] = []
      if IORegistryEntryCreateIterator(device, kIOServicePlane, IOOptionBits(kIORegistryIterateRecursively), &above) == KERN_SUCCESS {
        while case let entry = IOIteratorNext(above), entry != 0 {
          if let name = IOObjectCopyClass(entry)?.takeRetainedValue() as String?, !drivers.contains(name) { drivers.append(name) }
          IOObjectRelease(entry)
        }
        IOObjectRelease(above)
      }
      let line = hidLine(IOObjectCopyClass(device)?.takeRetainedValue() as String? ?? "-", drivers) {
        IORegistryEntryCreateCFProperty(device, $0 as CFString, kCFAllocatorDefault, 0)?.takeRetainedValue()
      }
      if let line { lines.append(line) }
    }
    return lines.sorted().joined(separator: "\n")
  }

  /// Without its name ("Zhang San's keyboard"), serial number and address. Nil for a device of this tablet's own drivers.
  static func hidLine(_ type: String, _ drivers: [String], _ property: (String) -> Any?) -> String? {
    guard !type.hasPrefix("Piano"), property("Built-In") as? Bool != true else { return nil }
    func number(_ key: String) -> Int? { (property(key) as? NSNumber)?.intValue }
    func id(_ key: String) -> String { number(key).map { String(format: "0x%04x", $0) } ?? "-" }
    let usages = (property("DeviceUsagePairs") as? [[String: Any]] ?? []).map { pair in
      ["DeviceUsagePage", "DeviceUsage"].map { String(format: "%02x", (pair[$0] as? NSNumber)?.intValue ?? 0) }.joined(separator: ":")
    }
    let map = property("ReportDescriptor") as? Data ?? Data()
    return "hid: vid=\(id("VendorID")) pid=\(id("ProductID")) transport=\(property("Transport") as? String ?? "-") class=\(type)"
      + " usages=\(usages.joined(separator: ",")) events=\(property("DeviceOpenedByEventSystem") as? Bool == true ? 1 : 0) max_input=\(number("MaxInputReportSize") ?? 0)"
      + " drivers=\(drivers.joined(separator: ",")) report_map_bytes=\(map.count) report_map=" + map.prefix(4096).map { String(format: "%02x", $0) }.joined()
  }

  /// The backlight as its driver last wrote it, in one line.
  static func readBacklight() -> String? {
    let service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleARMBacklight"))
    guard service != 0 else { return nil }
    defer { IOObjectRelease(service) }
    return ["code", "primary-code", "secondary-code", "lit", "auto-active"].map { key in
      "backlight-\(key)=\(IORegistryEntryCreateCFProperty(service, "piano-backlight-\(key)" as CFString, kCFAllocatorDefault, 0).map { "\($0.takeRetainedValue())" } ?? "-")"
    }.joined(separator: " ")
  }

  static func releaseVersion() -> String {
    guard let url = Bundle.main.url(forResource: "VERSION", withExtension: nil), let text = try? String(contentsOf: url, encoding: .utf8) else { return "" }
    return text.split(whereSeparator: \.isNewline).first.map(String.init) ?? ""
  }

  /// A tool's output, its last MAXBYTES, for at most SECONDS. What it printed before that counts.
  static func runBounded(_ tool: String, _ arguments: [String], _ maxBytes: Int, _ seconds: TimeInterval) -> String {
    let process = Process()
    process.executableURL = URL(fileURLWithPath: tool)
    process.arguments = arguments
    let pipe = Pipe()
    process.standardOutput = pipe
    process.standardError = FileHandle.nullDevice
    process.standardInput = FileHandle.nullDevice
    guard (try? process.run()) != nil else { return "" }
    let deadline = DispatchWorkItem { if process.isRunning { process.terminate() } }
    DispatchQueue.global(qos: .utility).asyncAfter(deadline: .now() + seconds, execute: deadline)
    var kept = Data()
    while case let block = pipe.fileHandleForReading.availableData, !block.isEmpty {
      kept.append(block)
      if kept.count > 2 * maxBytes { kept = Data(kept.suffix(maxBytes + 1)) }
    }
    process.waitUntilExit()
    deadline.cancel()
    return wholeLines(kept, limit: maxBytes)
  }

  // A partial first line could start inside a credential, after the label that identifies it.
  static func wholeLines(_ data: Data, limit: Int) -> String {
    guard data.count > limit else { return String(decoding: data, as: UTF8.self) }
    let tail = data.suffix(limit + 1)
    return String(decoding: tail.drop { $0 != 0x0a }.dropFirst(), as: UTF8.self)
  }
}

struct PianoReproBaseline {
  let startedAt: Date
  let sysctls: [(name: String, value: String)]
  let reports: Set<String>
}

struct PianoFeedbackMeta: Codable, Equatable {
  var source = "macos"
  var category: String
  var note: String
  var contact: String
  var piano_version: String
  var macos_build: String
  var ram_tier: String
  var storage_tier: String
  var hyperos_base: String
  var panic_count: Int
  var crash_headlines: [String]
  var repro_duration_sec: Int
}

struct PianoFeedbackBundle {
  let archive: Data      // .tar.gz
  let meta: PianoFeedbackMeta
  let summary: String    // SUMMARY.md, as in the archive
  let files: [(name: String, bytes: Int)]
}

final class PianoLogRecorder: @unchecked Sendable {   // every member below is used on `queue` only
  /// The inbox takes 3 MiB (MAX_BUNDLE in the Worker).
  static let maxArchive = 3 * 1024 * 1024
  static let interval: TimeInterval = 10
  private static let maxRing = 1024 * 1024
  private static let maxEvents = 5
  /// 1 MiB was 15 s of an unlock with everything it starts: the first 7 s of a 22 s recording were cut (W-510). It packs to a tenth.
  private static let maxReproLog = 4 * 1024 * 1024

  /// Read-only text states: GPU, its clocks and fences, CPU and heat, display, video, storage, Wi-Fi, Bluetooth, playback, the cover's authentication, sleep. Named one by one:
  /// some machdep.piano_* reads touch registers (piano_dpu_snapshot, piano_sdam_survey) or tell of networks (piano_wifi_join*).
  static let sysctls = [
    "piano_gpu_state", "piano_gpu_limits", "piano_gpu_recovery", "piano_gpu_refusals", "piano_gpu_busy", "piano_gpu_ifpc",
    "piano_gpu_idle_votes_state", "piano_gpu_places", "piano_gpu_frames", "piano_gpu_wire", "piano_gpu_battery_state", "piano_surface_sync",
    "piano_adreno_submit_retry",
    "piano_cpufreq_state", "piano_cpufreq_sched", "piano_cpufreq_gpu_floor", "piano_thermal_gap", "piano_policy", "piano_cpuidle",
    "piano_cpuidle_wake_stats",
    "piano_dpu_idle_state", "piano_dpu_panel_state", "piano_dpu_present_timing", "piano_dpu_direct_scanout", "piano_dark_idle_state", "piano_dp_state",
    "piano_video_vt_state", "piano_video_direct_state", "piano_video_timing", "piano_video_vt_timing",
    "piano_data_io",
    "piano_wifi_ends", "piano_wifi_conn_monitor", "piano_wifi_sae_state", "piano_wifi_aspm_state", "piano_wifi_reg_11d_state", "piano_wifi_scans",
    "piano_bt_poll_state", "piano_bt_audio_link", "piano_bt_links", "piano_bt_firmware",
    "piano_audio_play", "piano_audio_owner_stats", "piano_audio_amps", "piano_audio_spk_state", "piano_audio_mic_route_state", "piano_power_crit_state",
    "piano_power_charge", "piano_keyboard_auth",
    "piano_touch_state", "piano_touch_pen", "piano_camera_af_state", "piano_camera_rate",
    "piano_sleep", "piano_sleep_sched", "piano_boot_guard", "piano_last_halt", "piano_mem",
  ].map { "machdep." + $0 }
  private static let systemSysctls = ["kern.version", "kern.osversion", "kern.osproductversion", "kern.bootargs", "hw.model"]

  private let sources: PianoDiagSources
  private let sanitizer: () -> PianoLogSanitizer
  // Collecting takes a second of a core: background, so that the desktop goes first.
  private let queue = DispatchQueue(label: "com.unixnu.piano-monitor.recorder", qos: .background)
  private var ready = false
  private var lastWrite = Date.distantPast
  private var lastRecoveries: Int?
  private var keyboardFailed = false
  private var baseline: PianoReproBaseline?
  private var atStop: [(name: String, value: String)]?   // the states when the recording ended: the report is sent minutes later (W-646)
  private let pictures: PianoPictureLog   // it has a queue of its own

  init(sources: PianoDiagSources = PianoDiagSources(), sanitizer: @escaping () -> PianoLogSanitizer = { PianoLogSanitizer(identity: .current()) }) {
    self.sources = sources
    self.sanitizer = sanitizer
    pictures = PianoPictureLog(sources: sources)
  }

  // MARK: The recorder. It rides on the menu bar's own sample: no timer, and none taken while the tablet sleeps or is locked.

  func record(_ sample: Sample, at now: Date = Date()) {
    queue.async { self.write(sample, at: now) }
  }

  private func write(_ s: Sample, at now: Date) {
    // The clock may step back (it is set after boot): then the last write says nothing.
    guard now.timeIntervalSince(lastWrite) >= Self.interval || now < lastWrite else { return }
    lastWrite = now
    prepare()
    func number(_ v: Double?, _ digits: Int = 0) -> String { v.map { String(format: "%.\(digits)f", $0) } ?? "null" }
    let recovery = sources.sysctl("machdep.piano_gpu_recovery") ?? ""
    let recoveries = Self.counter("recoveries", in: recovery)
    let clusters = s.clusters.map { number($0.nowMhz) }.joined(separator: ",")
    let line = "{\"t\":\(Int(now.timeIntervalSince1970)),\"up\":\(Int(ProcessInfo.processInfo.systemUptime)),\"cpu\":[\(clusters)],"
      + "\"gpu\":\(s.gpu.have ? number(s.gpu.mhz) : "null"),\"cap\":\(s.gpu.have ? number(s.gpu.capMhz) : "null"),\"gpuC\":\(s.gpu.have ? number(s.gpu.rawDC / 10, 1) : "null"),"
      + "\"skinC\":\(number(s.skinMC.map { $0 / 1000 }, 1)),\"battC\":\(number(s.battMC.map { $0 / 1000 }, 1)),\"soc\":\(number(s.socPct ?? s.battery.pct)),"
      + "\"packW\":\(number(s.battery.packWatts, 2)),\"sysW\":\(number(s.battery.sysWatts, 2)),\"rec\":\(recoveries.map(String.init) ?? "null"),\"kbd\":\(s.keyboardLinkFailed ? 1 : 0)}\n"
    append(line, to: sources.logs.appendingPathComponent("ring-current.jsonl"))
    if let recoveries, let last = lastRecoveries, recoveries > last { freeze("gpu-recovery", recovery, at: now) }
    if s.keyboardLinkFailed && !keyboardFailed { freeze("keyboard-link", "The keyboard link failed.\n", at: now) }
    lastRecoveries = recoveries ?? lastRecoveries
    keyboardFailed = s.keyboardLinkFailed
  }

  /// "recoveries 3 replay_recoveries 1 ..." -> 3
  static func counter(_ name: String, in text: String) -> Int? {
    let words = text.split(whereSeparator: \.isWhitespace)
    guard let at = words.firstIndex(where: { $0 == name }), at + 1 < words.count else { return nil }
    return Int(words[at + 1])
  }

  /// A new boot moves current -> prev-1 -> prev-2.
  private func prepare() {
    guard !ready else { return }
    ready = true
    let fm = FileManager.default
    try? fm.createDirectory(at: sources.logs, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
    let marker = sources.logs.appendingPathComponent("boot")
    let boot = sources.sysctl("kern.bootsessionuuid") ?? ""
    let before = (try? String(contentsOf: marker, encoding: .utf8)) ?? ""
    guard boot != before else { return }
    let ring = ["current", "prev-1", "prev-2"].map { sources.logs.appendingPathComponent("ring-\($0).jsonl") }
    if !before.isEmpty {
      try? fm.removeItem(at: ring[2])
      try? fm.moveItem(at: ring[1], to: ring[2])
      try? fm.moveItem(at: ring[0], to: ring[1])
    }
    try? boot.write(to: marker, atomically: true, encoding: .utf8)
  }

  private func append(_ line: String, to url: URL) {
    let data = Data(line.utf8)
    if let size = try? url.resourceValues(forKeys: [.fileSizeKey]).fileSize, size + data.count > Self.maxRing,
       let whole = try? Data(contentsOf: url) {
      // Seven tenths stay, so that this happens once in hours; the first line kept is a whole one.
      let kept = whole.suffix(Self.maxRing * 7 / 10)
      try? (Data(kept.drop { $0 != 0x0a }.dropFirst()) + data).write(to: url, options: .atomic)
      return
    }
    if let file = try? FileHandle(forWritingTo: url) {
      defer { try? file.close() }
      _ = try? file.seekToEnd()
      try? file.write(contentsOf: data)
    } else {
      try? data.write(to: url)
    }
  }

  /// The states at the moment something went wrong: by the time a user writes, the counters have moved on.
  private func freeze(_ reason: String, _ detail: String, at now: Date) {
    let folder = sources.logs.appendingPathComponent("events", isDirectory: true)
    try? FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
    let text = "\(reason) at \(Self.stamp(now))\n\(detail)\n" + Self.render(readSysctls())
    try? sanitizer().sanitize(text).write(to: folder.appendingPathComponent("\(Self.stamp(now))-\(reason).txt"), atomically: true, encoding: .utf8)
    let all = ((try? FileManager.default.contentsOfDirectory(at: folder, includingPropertiesForKeys: nil)) ?? []).sorted { $0.lastPathComponent > $1.lastPathComponent }
    for old in all.dropFirst(Self.maxEvents) { try? FileManager.default.removeItem(at: old) }
  }

  // MARK: The recording of a reproduction, T0 to T1.

  func startRepro(_ done: @escaping @MainActor @Sendable (Date) -> Void) {
    queue.async {
      let start = PianoReproBaseline(startedAt: Date(), sysctls: self.readStates(), reports: Set(self.reportFiles().map(\.lastPathComponent)))
      self.baseline = start
      self.atStop = nil
      self.pictures.start()
      Task { @MainActor in done(start.startedAt) }
    }
  }

  func stopRepro() {
    queue.async {
      self.pictures.stop()
      if self.baseline != nil { self.atStop = self.readStates() }
    }
  }

  func cancelRepro() {
    queue.async {
      self.pictures.stop()
      self.baseline = nil
      self.atStop = nil
    }
  }

  // MARK: The bundle.

  func collect(category: PianoFeedbackCategory, note: String, contact: String, until end: Date? = nil,
               _ done: @escaping @MainActor @Sendable (PianoFeedbackBundle) -> Void) {
    queue.async {
      let bundle = self.build(category: category, note: note, contact: contact, end: end ?? Date())
      Task { @MainActor in done(bundle) }
    }
  }

  private func build(category: PianoFeedbackCategory, note: String, contact: String, end: Date) -> PianoFeedbackBundle {
    prepare()
    // First: after a second of reading reports, ps would show this app at 90 % of a core and not what the tablet was doing.
    let processes = PianoDiagCore.formatProcessSnapshot(
      psOutput: sources.run("/bin/ps", ["-axo", "pid,ppid,state,%cpu,%mem,rss,etime,comm"], 256 * 1024, 3),   // comm: never the arguments
      vmStatOutput: sources.run("/usr/bin/vm_stat", [], 32 * 1024, 3))
    // The GPU driver answers in the log, read below.
    _ = sources.run("/usr/bin/notifyutil", ["-p", "com.unixnu.piano.direct.stats"], 1024, 2)
    let clean = sanitizer()
    // `last` goes first when the whole is too large.
    var files: [(name: String, text: String)] = []
    func add(_ name: String, _ text: String) {
      if !text.isEmpty { files.append((clean.sanitize(name), clean.sanitize(text))) }
    }

    let states = readStates()
    let menu = sources.menuInput().map { [("piano-menu", $0)] } ?? []
    let torch = sources.torch().map { [("PianoTorch", $0)] } ?? []
    add("sysctls.txt", Self.render(Self.systemSysctls.compactMap { name in sources.sysctl(name).map { (name, $0) } } + menu + torch + states))
    for name in ["ring-current.jsonl", "ring-prev-1.jsonl", "ring-prev-2.jsonl"] {
      add(name, Self.tail(sources.logs.appendingPathComponent(name), Self.maxRing))
    }
    let console = Self.withoutInputLines(Self.tail(sources.lastConsole, 128 * 1024))
    add("last-console.txt", console)
    // Which pen is connected now, its HID report map and whether the driver took it; then the last pairings.
    let pen = sources.run("/usr/local/bin/piano-pen-pair", ["status"], 16 * 1024, 3)
    add("pen-pair.txt", pen + Self.tail(sources.penPair, 64 * 1024))
    add("input-devices.txt", sources.hidDevices())
    // W-661: whether the fingerprint sensor's files and driver are there, and whose service answers macOS.
    add("touchid.txt", sources.run("/usr/local/libexec/piano-touchid", ["state"], 4 * 1024, 5))
    let events = (try? FileManager.default.contentsOfDirectory(at: sources.logs.appendingPathComponent("events"), includingPropertiesForKeys: nil)) ?? []
    for event in events.sorted(by: { $0.lastPathComponent < $1.lastPathComponent }) { add("events/" + event.lastPathComponent, Self.tail(event, 64 * 1024)) }

    // Reports macOS has written. A report is read whole (a browser's is megabytes of JSON) up to 8 MiB.
    let reports = reportFiles()
    var texts: [String: String] = [:]
    var crashes: [PianoDiagReportInput] = [], hangs: [PianoDiagReportInput] = []
    if let panic = Self.panicReport(fromConsole: console) { crashes.append(panic) }
    for url in reports {
      let name = url.lastPathComponent
      let input = PianoDiagReportInput(fileName: name, content: Self.head(url, 8 * 1024 * 1024))
      // Also catch renamed reports whose executable is under Library/Input Methods.
      guard !Self.isInputReport(String(input.content.prefix(8192))) else { continue }
      texts[name] = input.content
      if url.pathExtension == "ips" { crashes.append(input) } else { hangs.append(input) }
    }
    let ips = PianoDiagCore.summarizeIpsReports(crashes)
    let hang = PianoDiagCore.summarizeHangReports(hangs)
    if ips.totalReports > 0 { add("crash-summary.txt", ips.summaryText) }
    if hang.totalReports > 0 { add("hang-summary.txt", hang.summaryText) }
    add("processes.txt", processes)
    // W-625: render pipelines WindowServer could not compile. The driver logs each function once, mostly long before these 5 minutes.
    add("gpu-pipelines.txt", sources.run("/usr/bin/log", ["show", "--last", "1m", "--style", "compact", "--no-pager", "--predicate", Self.pipelinePredicate], 16 * 1024, 15))

    var seconds = 0
    if let start = baseline {
      seconds = max(1, Int(end.timeIntervalSince(start.startedAt).rounded()))
      let new = Set(texts.keys).subtracting(start.reports).sorted()
      var text = "T0 \(Self.logTime(start.startedAt))\nT1 \(Self.logTime(end))\n\(seconds) s\nnew reports: \(new.isEmpty ? "none" : new.joined(separator: ", "))\n"
      let before = Dictionary(start.sysctls.map { ($0.name, $0.value) }, uniquingKeysWith: { $1 })
      for (name, value) in atStop ?? states where before[name] != value { text += "\n=== \(name) ===\n--- T0\n\(before[name] ?? "-")\n--- T1\n\(value)\n" }
      add("repro.txt", text)
      pictures.stop()
      add("pictures.txt", pictures.recorded)
      add("log-repro.txt", unifiedLog(["--start", Self.logTime(start.startedAt), "--end", Self.logTime(end.addingTimeInterval(1))], Self.maxReproLog))
    } else {
      add("log-5m.txt", unifiedLog(["--last", "5m"], 512 * 1024))
    }
    for name in ips.selectedRawFiles + hang.selectedRawFiles {
      if let text = texts[name], !text.isEmpty {
        let excerpt = clean.sanitize(text).utf8.prefix(1024 * 1024)
        files.append((clean.sanitize("reports/" + name), String(decoding: excerpt, as: UTF8.self)))
      }
    }

    let meta = PianoFeedbackMeta(
      category: category.rawValue,
      note: String(clean.sanitize(note.trimmingCharacters(in: .whitespacesAndNewlines)).prefix(2000)),
      contact: String(clean.sanitize(contact.trimmingCharacters(in: .whitespacesAndNewlines)).prefix(80)),
      piano_version: clean.sanitize(sources.version), macos_build: clean.sanitize(sources.sysctl("kern.osversion") ?? ""),
      ram_tier: Self.ramTier(ProcessInfo.processInfo.physicalMemory), storage_tier: Self.systemVolume(),
      hyperos_base: "",   // Android's partitions are not readable here; the installer knows it
      panic_count: ips.panicCount, crash_headlines: (ips.titles + hang.titles).prefix(12).map { String(clean.sanitize($0).prefix(200)) },
      repro_duration_sec: seconds)
    return Self.pack(files, meta: meta, category: category, states: (states + [("pen-dock", Self.penDock(pen)), ("touch-fingers", Self.touchMode(start: baseline?.sysctls, stop: atStop, now: states))]).map { ($0.name, clean.sanitize($0.value)) })
  }

  /// SUMMARY.md and meta.json always go in; the largest file leaves until the rest fits.
  static func pack(_ input: [(name: String, text: String)], meta: PianoFeedbackMeta, category: PianoFeedbackCategory, states: [(String, String)],
                   limit: Int = maxArchive) -> PianoFeedbackBundle {
    var files = input
    var dropped: [String] = []
    let encoder = JSONEncoder()
    encoder.outputFormatting = [.prettyPrinted, .sortedKeys, .withoutEscapingSlashes]
    let json = (try? encoder.encode(meta)) ?? Data()
    while true {
      let summary = Self.summary(meta, category: category, states: states, dropped: dropped)
      let all = [("SUMMARY.md", Data(summary.utf8)), ("meta.json", json)] + files.map { ($0.name, Data($0.text.utf8)) }
      let archive = PianoTarGz.make(all)
      guard archive.count > limit, let largest = files.indices.max(by: { files[$0].text.utf8.count < files[$1].text.utf8.count }) else {
        return PianoFeedbackBundle(archive: archive, meta: meta, summary: summary, files: all.map { ($0.0, $0.1.count) })
      }
      dropped.append(files.remove(at: largest).name)
    }
  }

  private static func summary(_ meta: PianoFeedbackMeta, category: PianoFeedbackCategory, states: [(String, String)], dropped: [String]) -> String {
    let value = Dictionary(states, uniquingKeysWith: { $1 })
    func firstLine(_ name: String) -> String { value["machdep." + name]?.split(whereSeparator: \.isNewline).first.map(String.init) ?? "-" }
    var text = "# UniXNU 平板诊断摘要\n\n- 分类：\(category.title)\n"
    if !meta.note.isEmpty { text += "- 描述：\(meta.note)\n" }
    if !meta.contact.isEmpty { text += "- 联系昵称：\(meta.contact)\n" }
    text += "- 版本：UniXNU \(meta.piano_version.isEmpty ? "-" : meta.piano_version) · macOS \(meta.macos_build) · 内存 \(meta.ram_tier) · \(meta.storage_tier)\n"
    if meta.repro_duration_sec > 0 { text += "- 复现录制：\(meta.repro_duration_sec) 秒\n" }
    text += "- 内核崩溃：\(meta.panic_count)\n- GPU：\(firstLine("piano_gpu_state"))\n- GPU 恢复：\(firstLine("piano_gpu_recovery"))\n- 播放：\(firstLine("piano_audio_play"))\n- 屏幕手指：\(value["touch-fingers"] ?? "-")\n- 上次关机：\(firstLine("piano_last_halt"))\n"
    if let dock = value["pen-dock"], !dock.isEmpty { text += "- 触控笔充电位：\(dock)\n" }
    if !meta.crash_headlines.isEmpty { text += "\n## 崩溃与卡死\n" + meta.crash_headlines.map { "- \($0)\n" }.joined() }
    if !dropped.isEmpty { text += "\n因大小限制未附上：\(dropped.joined(separator: "、"))\n" }
    return text + "\n已去除序列号、设备标识、网络名称、MAC、IP、用户名和邮箱；不含任何键盘输入。\n"
  }

  // MARK: Reading.

  private func readStates() -> [(name: String, value: String)] {
    readSysctls() + (sources.touchMode().map { [(name: PianoTouchModeBridge.sysctlName, value: $0 == 1 ? "1 (触控板模式)" : "\($0) (直接触摸)")] } ?? [])
  }

  /// What a finger on the glass does. A recording made in trackpad mode was sent after the user had left that mode, and the summary told the
  /// mode of that moment as if it were the recording's (W-646).
  private static func touchMode(start: [(name: String, value: String)]?, stop: [(name: String, value: String)]?, now: [(name: String, value: String)]) -> String {
    func mode(_ states: [(name: String, value: String)]) -> String { states.last { $0.name == PianoTouchModeBridge.sysctlName }?.value ?? "-" }
    guard let start, mode(start) != mode(now) || mode(stop ?? now) != mode(now) else { return mode(now) }
    return "录制开始时 \(mode(start))，录制结束时 \(mode(stop ?? now))，现在 \(mode(now))"
  }

  private func readSysctls() -> [(name: String, value: String)] {
    Self.sysctls.compactMap { name in
      sources.sysctl(name).map { (name, String(decoding: Data($0.utf8).prefix(32 * 1024), as: UTF8.self).trimmingCharacters(in: .newlines)) }
    }
  }

  /// What piano-pen-pair status says of the pen's charger: its phase, why it stopped and when its chip answered (docs/drivers/stylus.md).
  static func penDock(_ status: String) -> String {
    guard let mark = status.range(of: "] dock: ") else { return "" }
    return String(status[mark.upperBound...].prefix { !$0.isNewline })
  }

  private static func render(_ states: [(name: String, value: String)]) -> String {
    states.map { "=== \($0.name) ===\n\($0.value)\n\n" }.joined()
  }

  /// The newest 64 reports, newest first.
  private func reportFiles() -> [URL] {
    var found: [(url: URL, date: Date)] = []
    for folder in sources.reports {
      for place in [folder, folder.appendingPathComponent("Retired", isDirectory: true)] {
        for url in (try? FileManager.default.contentsOfDirectory(at: place, includingPropertiesForKeys: [.contentModificationDateKey, .isRegularFileKey])) ?? []
        where ["ips", "spin", "hang", "diag"].contains(url.pathExtension) {
          guard !Self.isInputReport(url.lastPathComponent), let values = try? url.resourceValues(forKeys: [.contentModificationDateKey, .isRegularFileKey]), values.isRegularFile == true else { continue }
          found.append((url, values.contentModificationDate ?? .distantPast))
        }
      }
    }
    return found.sorted { ($0.date, $0.url.lastPathComponent) > ($1.date, $1.url.lastPathComponent) }.prefix(64).map(\.url)
  }

  /// piano-state's copy starts "== PANIC of the previous boot, 532 ms after its start ==" and the panic's own line follows.
  static func panicReport(fromConsole text: String) -> PianoDiagReportInput? {
    guard text.hasPrefix("== PANIC of the previous boot") else { return nil }
    let lines = text.split(whereSeparator: \.isNewline).dropFirst().prefix { !$0.hasPrefix("== ") }.prefix(60)
    guard !lines.isEmpty, let body = try? JSONSerialization.data(withJSONObject: ["panicString": lines.joined(separator: "\n")]) else { return nil }
    return PianoDiagReportInput(fileName: "panic-last-console", content: "{\"bug_type\":\"210\"}\n" + String(decoding: body, as: UTF8.self))
  }

  private static func isInputReport(_ header: String) -> Bool {
    header.range(of: #"(?i)Input Methods/|Input Methods\\/|InputMethod|PianoTouchKeyboard|piano-osk|TextInput|KeyboardServices|\b(?:IMK\w*|SCIM|TCIM|Squirrel|Rime)\b"#,
                 options: .regularExpression) != nil
  }

  // The previous boot's console doesn't go through log show's predicate. Keep link failures, omit key events.
  private static func withoutInputLines(_ text: String) -> String {
    text.replacingOccurrences(of: #"(?im)^.*(?:PianoTouchKeyboard|piano-osk|TextInput|InputMethod|key report|keycode|key(?:Down|Up)\b).*(?:\r?\n|$)"#,
                              with: "", options: .regularExpression)
  }

  /// Without the input methods' own lines: they are nobody's business here.
  static let logPredicate = "(" + PianoDiagCore.unifiedLogPredicate() + ") AND NOT (process CONTAINS[c] \"osk\" OR process CONTAINS[c] \"TouchKeyboard\""
    + " OR process CONTAINS[c] \"imk\" OR process CONTAINS[c] \"TextInput\" OR process CONTAINS[c] \"SCIM\" OR process CONTAINS[c] \"TCIM\""
    + " OR process CONTAINS[c] \"Rime\" OR process CONTAINS[c] \"Squirrel\" OR process CONTAINS[c] \"inputmethod\""
    + " OR processImagePath CONTAINS[c] \"/Input Methods/\" OR process CONTAINS[c] \"KeyboardServices\""
    + " OR eventMessage CONTAINS[c] \"key report\" OR eventMessage CONTAINS[c] \"keycode\""
    + " OR subsystem CONTAINS[c] \"inputmethod\" OR subsystem CONTAINS[c] \"TextInput\" OR subsystem CONTAINS[c] \"keyboard\")"

  static let pipelinePredicate = "process == \"WindowServer\" AND subsystem == \"com.unixnu.piano.direct\" AND category == \"stats\""
    + " AND eventMessage CONTAINS \"group=pipeline \""

  private func unifiedLog(_ window: [String], _ maxBytes: Int) -> String {
    let log = sources.run("/usr/bin/log", ["show"] + window + ["--style", "compact", "--no-debug", "--no-info", "--no-pager", "--predicate", Self.logPredicate], maxBytes, 15)
    return Self.withoutInputLines(log)
  }

  private static func tail(_ url: URL, _ maxBytes: Int) -> String {
    guard let file = try? FileHandle(forReadingFrom: url) else { return "" }
    defer { try? file.close() }
    let size = (try? file.seekToEnd()) ?? 0
    let count = UInt64(maxBytes + 1)
    try? file.seek(toOffset: size > count ? size - count : 0)
    return PianoDiagSources.wholeLines((try? file.read(upToCount: maxBytes + 1)) ?? Data(), limit: maxBytes)
  }

  private static func head(_ url: URL, _ maxBytes: Int) -> String {
    guard let file = try? FileHandle(forReadingFrom: url) else { return "" }
    defer { try? file.close() }
    return String(decoding: (try? file.read(upToCount: maxBytes)) ?? Data(), as: UTF8.self)
  }

  /// The kernel sees less than the fitted memory (firmware's share); the tablet comes with 8 to 24 GB.
  static func ramTier(_ bytes: UInt64) -> String {
    let gib = Double(bytes) / 1_073_741_824
    return [8, 12, 16, 24].first { gib <= Double($0) }.map { "\($0)GB" } ?? "\(Int(gib.rounded()))GB"
  }

  /// The size of macOS's own part: macOS does not see the whole disk, so 256 GB, 512 GB or 1 TB would be a guess.
  private static func systemVolume() -> String {
    let size = (try? FileManager.default.attributesOfFileSystem(forPath: NSHomeDirectory())[.systemSize] as? NSNumber)?.int64Value ?? 0
    return size > 0 ? "macOS \(size / 1_000_000_000)GB" : ""
  }

  static func stamp(_ date: Date) -> String { format("yyyyMMdd-HHmmss", date) }
  private static func logTime(_ date: Date) -> String { format("yyyy-MM-dd HH:mm:ss", date) }
  private static func format(_ pattern: String, _ date: Date) -> String {
    let formatter = DateFormatter()
    formatter.locale = Locale(identifier: "en_US_POSIX")   // a Buddhist or Japanese calendar would change the year
    formatter.dateFormat = pattern
    return formatter.string(from: date)
  }
}

/// One .tar.gz from memory. tar(1) and ditto would write the user's name and number into every entry.
enum PianoTarGz {
  static func make(_ files: [(String, Data)]) -> Data {
    var tar = Data()
    for (name, data) in files {
      var header = [UInt8](repeating: 0, count: 512)
      func put(_ text: String, _ at: Int, _ room: Int) { for (i, byte) in text.utf8.prefix(room).enumerated() { header[at + i] = byte } }
      put(name, 0, 100)
      put("0000644\0", 100, 8)
      put("0000000\0", 108, 8)
      put("0000000\0", 116, 8)
      put(String(format: "%011lo\0", data.count), 124, 12)
      put("00000000000\0", 136, 12)
      put("        ", 148, 8)
      put("0", 156, 1)
      put("ustar\0" + "00", 257, 8)
      put(String(format: "%06lo\0 ", header.reduce(0) { $0 + Int($1) }), 148, 8)
      tar.append(contentsOf: header)
      tar.append(data)
      tar.append(Data(count: (512 - data.count % 512) % 512))
    }
    tar.append(Data(count: 1024))
    // NSData's "zlib" is a raw deflate stream (RFC 1951), which is what gzip (RFC 1952) wraps.
    let body = (try? (tar as NSData).compressed(using: .zlib)) as Data? ?? Data()
    var out = Data([0x1f, 0x8b, 8, 0, 0, 0, 0, 0, 0, 0xff])
    out.append(body)
    for value in [crc32(tar), UInt32(truncatingIfNeeded: tar.count)] { withUnsafeBytes(of: value.littleEndian) { out.append(contentsOf: $0) } }
    return out
  }

  private static let table: [UInt32] = (0..<256).map { i in (0..<8).reduce(UInt32(i)) { c, _ in c & 1 == 1 ? 0xedb8_8320 ^ (c >> 1) : c >> 1 } }
  private static func crc32(_ data: Data) -> UInt32 {
    ~data.withUnsafeBytes { bytes in bytes.reduce(UInt32.max) { table[Int(($0 ^ UInt32($1)) & 0xff)] ^ ($0 >> 8) } }
  }
}
