// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// makeIps and the cases of duplicated crashes: GuangYiDing/OPPO-Pad-Mini-macOS-Release c35cf89582a94cb484649b448839ea98672d941d,
// tests/diag_core_swift_test.swift. The rest is Piano's.
//
// feedback_tests VECTORS WORKDIR INBOX_URL REFUSING_URL. Reads and writes in WORKDIR only; no tool is run but tar.
import Foundation

nonisolated(unsafe) var checks = 0
func check(_ ok: @autoclosure () -> Bool, _ what: String, line: Int = #line) {
  checks += 1
  if !ok() { print("FAIL line \(line): \(what)"); exit(1) }
}

struct Vectors: Decodable {
  struct Leak: Decodable { let text: String; let gone: [String]; let kept: [String]? }
  let leaks: [Leak]
  let keeps: [String]
}

func makeIps(proc: String, type: String, signal: String, image: String, symbol: String, path: String = "/System/Library/Frameworks/ImageIO.framework/ImageIO") -> String {
  let body: [String: Any] = [
    "procName": proc, "exception": ["type": type, "signal": signal], "faultingThread": 0, "crashReporterKey": "FAKE-KEY-0001",
    "procPath": "/Users/zhangsan/Applications/\(proc)",  // privacy-scan: ok (made up)
    "threads": [["triggered": true, "frames": [["imageIndex": 0, "imageOffset": 0x7c3ac, "symbol": symbol, "symbolLocation": 384]]]],
    "usedImages": [["name": image, "uuid": "11111111-2222-3333-4444-555555555555", "path": path, "base": 0x1_9a00_0000]],
  ]
  return "{\"app_name\":\"\(proc)\",\"bug_type\":\"309\"}\n" + String(decoding: try! JSONSerialization.data(withJSONObject: body), as: UTF8.self)
}

func makePanic(_ text: String) -> String {
  "{\"bug_type\":\"210\"}\n" + String(decoding: try! JSONSerialization.data(withJSONObject: ["build": "macOS 27.3", "panicString": text]), as: UTF8.self)
}

/// A cover that stopped typing, as PianoKeyboard.cpp authText writes it (no UID, challenge or token is in it).
private let kMenuInput = "touch:scanning,940,31,14,6,1,1,4980,1548,0100000000000000,a502310233020000,keys:ready,16,1700,1,0,2050,2"
private let kTorch = "piano-torch-ma 0\npiano-torch-state off unconfirmed (a write or its read-back failed)\npiano-torch-survey 4ch rev 01 off; APID 617 owner EE 0; writable"
private let kCoverAuthState = "auth=1 cover=1 running=1 attached_s=1500 requests=8 first=2 unanswered=8 last_value=0x64 request_s=1020 inits=3 challenges=3 tokens=0 failed=3 stale=0 stage=\"idle\" token_s=-1 keys=412 key_s=1015 touches=0 accel=51234 accel_s=0 service=\"FAILED\" step=load rc=-5 failed_step=5 result=-1442840563 scm=0 bridges=1 image=90112 callbacks=9 rpmb_reads=4 rpmb_writes_refused=0 rpmb_errors=0 token_ms=0"

private let kTouchId = "switched_off=0 driver=1 files=ok service=ours memory-held=No sensor-powered=No rpmb-reads=0"
private let kHidKeyboard = "hid: vid=0x05ac pid=0x0255 transport=Bluetooth class=IOHIDUserDevice usages=01:06,01:02 events=1 max_input=9 drivers=IOHIDInterface,AppleUserHIDEventDriver report_map_bytes=6 report_map=05010906a101"

/// The states and tools of a made-up tablet; what was asked of it is kept.
final class FakeTablet: @unchecked Sendable {
  private let lock = NSLock()
  private var values: [String: String] = ["kern.bootsessionuuid": "BOOT-1", "kern.osversion": "26C62", "machdep.piano_gpu_recovery": "recoveries 0 replays 0",
                                          "machdep.piano_last_halt": "clean", "machdep.piano_audio_play": "speaker running; hal-late 783 frames 178448", "machdep.piano_keyboard_auth": kCoverAuthState, "machdep.piano_wifi_ends": "peer 02:00:5e:aa:bb:cc"]  // privacy-scan: ok (made up)
  private var commands: [[String]] = []
  subscript(name: String) -> String? {
    get { lock.withLock { values[name] } }
    set { lock.withLock { values[name] = newValue } }
  }
  var ran: [[String]] { lock.withLock { commands } }
  func run(_ tool: String, _ arguments: [String]) -> String {
    lock.withLock { commands.append([tool] + arguments) }
    if tool.hasSuffix("log"), arguments.last == PianoLogRecorder.pipelinePredicate {
      // The driver answers the notification only.
      return ran.contains(["/usr/bin/notifyutil", "-p", "com.unixnu.piano.direct.stats"]) ? kPipelines + "\n" : ""
    }
    return tool.hasSuffix("log") ? "kernel: PianoWifi joined ssid=\"Lab Wi-Fi 5G\" from 198.51.100.7 on Xiaomi-Pad-8-Pro-3fa9 (3FA9)\n"
      : tool.hasSuffix("ps") ? "  PID  PPID STAT %CPU %MEM RSS ELAPSED COMM\n  1 0 Ss 0.0 0.1 1000 01:00 /Users/zhangsan/bin/tool\n"  // privacy-scan: ok (made up)
      : tool.hasSuffix("piano-pen-pair") && arguments == ["status"] ? kPenHid + "\n" + kPenDock + "\n"
      : tool == "/usr/local/libexec/piano-touchid" && arguments == ["state"] ? kTouchId + "\n" : ""
  }
}

let kPipelines = "direct_stats v=1 pid=412 proc=WindowServer group=pipeline render_failed=1 render_fallback_empty=1 render_fallback_last=glass_background_cr_lph"
/// What piano-pen-pair status says with a Focus Pen Pro connected: its report map is 137 bytes of hex on one line.
let kPenHid = "hid: vid=0x0022 pid=0x5081 kind=\"Focus Pen Pro (P81c)\" driver_takes_it=1 transport=Bluetooth Low Energy max_input=21 report_map_bytes=137 report_map=" +
  "05010902a1010901a1008501050919012908150025019508750181020501093009311580257f75089502810609381580257f750895018106c0c0052009200903a1" +
  "018506150026ff00750895148102c005010906a10185020507194b296e154b256e750895018100c00957a101850515002600407510950409578106150025ff7508950609578106c0"
/// Its line on the charger. The address is never in it, only whether one was read.
let kPenDock = "2026-12-31T20:00:01.000+0800 [1] dock: driver=1 phase=stopped docked=1 attached=0 address=none stop=bus error=-6 chip_answer_ms=none supply_errors=0 bus_errors=4"
/// The driver's word on the Bluetooth links (package/PianoBluetooth/BtLinkWatch.h, W-660): made up.
let kBtLinks = "now-ms=7450123 le=1 voice=1 changes=5 | 040 15.00/0/3000@7100345 rx=48211 | refused: fdd0.02.01 fdd0.02.03 fc57 | 7100340 040 new 30.00/4/5000 | 7100345 040 now 15.00/0/3000 | 7320111 042 voice 12+4 | 7320500 040 mac asks 11.25-15.00/0/3000 | 7320650 040 kept, status 1a"
let kPenState = "connected=1 model=3 scan=3 allowed=1 service=1 scan_failed=0 r0=0 r1=0 r2=4 r5=812 force_refused=0 force_hardest=16383 force_gap_ms=71 penframes=640 kind=\"Focus Pen Pro (P81c)\""

@main
struct FeedbackTests {
  static let secrets = ["Lab Wi-Fi 5G", "198.51.100.7", "3fa9", "zhangsan", "02:00:5e", "FAKE-KEY-0001", "z@example.com"]   // privacy-scan: ok (made up)

  @MainActor static func main() async throws {
    let arguments = CommandLine.arguments
    let work = URL(fileURLWithPath: arguments[2], isDirectory: true)
    try sanitizer(URL(fileURLWithPath: arguments[1]))
    reports()
    hidDevices()
    try await recorder(work.appendingPathComponent("recorder", isDirectory: true))
    try size(work)
    try await upload(work.appendingPathComponent("upload", isDirectory: true), inbox: arguments[3], refusing: arguments[4])
    await community(arguments[3], refusing: arguments[4])
    print("feedback: \(checks) checks passed")
  }

  /// The question about the users' group: an answer, or nothing at all, and never for long.
  static func community(_ inbox: String, refusing: String) async {
    for _ in 0..<2 {   // the second would show a cookie that was kept
      let answer = await PianoFeedbackClient(endpoint: inbox, timeout: 5).community()
      check(answer.flatMap(PianoCommunityGroup.read)?.number == "987654321", "the server's group")
    }
    for endpoint in ["", "http://feedback.example", "http://127.0.0.1:1", refusing, refusing + "/redirect"] {
      let answer = await PianoFeedbackClient(endpoint: endpoint, timeout: 5).community()
      check(answer == nil, "'\(endpoint)' gives no group")
    }
    let start = ContinuousClock.now
    let late = await PianoFeedbackClient(endpoint: inbox + "/stall", timeout: 0.5).community()
    check(late == nil && ContinuousClock.now - start < .seconds(2.5), "a server that does not answer")
  }

  static func hidDevices() {
    let device: [String: Any] = [
      "VendorID": 0x05ac, "ProductID": 0x0255, "Transport": "Bluetooth", "MaxInputReportSize": 9, "DeviceOpenedByEventSystem": true,
      "DeviceUsagePairs": [["DeviceUsagePage": 1, "DeviceUsage": 6], ["DeviceUsagePage": 1, "DeviceUsage": 2]],
      "ReportDescriptor": Data([5, 1, 9, 6, 0xa1, 1]), "Product": "zhangsan's keyboard", "Manufacturer": "zhangsan", "SerialNumber": "FAKE-KEY-0001",
      "DeviceAddress": "02-00-5e-aa-bb-cc", "PhysicalDeviceUniqueID": "FAKE-KEY-0001",   // privacy-scan: ok (made up)
    ]
    let line = PianoDiagSources.hidLine("IOHIDUserDevice", ["IOHIDInterface", "AppleUserHIDEventDriver"]) { device[$0] }
    check(line == kHidKeyboard, "a keyboard with a trackpad, without its name, serial number and address: \(line ?? "-")")
    check(PianoDiagSources.hidLine("PianoTouchMT", []) { device[$0] } == nil, "not the tablet's own")
    check(PianoDiagSources.hidLine("IOHIDDevice", []) { $0 == "Built-In" ? true : device[$0] } == nil, "nor what is built in")
    check(PianoDiagSources.hidLine("IOHIDDevice", []) { _ in nil } ==
            "hid: vid=- pid=- transport=- class=IOHIDDevice usages= events=0 max_input=0 drivers= report_map_bytes=0 report_map=", "a device that says nothing")
    check(PianoDiagSources.readHidDevices().split(separator: "\n").allSatisfy { $0.hasPrefix("hid: vid=") }, "this computer's, read")
  }

  static func sanitizer(_ file: URL) throws {
    let vectors = try JSONDecoder().decode(Vectors.self, from: Data(contentsOf: file))
    check(vectors.leaks.count > 20 && vectors.keeps.count > 5, "vectors read")
    let plain = PianoLogSanitizer()
    for leak in vectors.leaks {
      let text = plain.sanitize(leak.text)
      for word in leak.gone { check(!text.contains(word), "\(word) left in: \(text)") }
      for word in leak.kept ?? [] { check(text.contains(word), "\(word) lost from: \(text)") }
      check(plain.sanitize(text) == text, "a second pass changes: \(text)")
    }
    for text in vectors.keeps { check(plain.sanitize(text) == text, "changed: \(plain.sanitize(text))") }

    var id = PianoIdentity()
    id.addHostName("Xiaomi Pad 8 Pro (3fa9)")
    id.add("张三", "<user>")
    id.add("alice", "<user>")
    id.add("Lab.Net", "<SSID>")
    id.add("piano", "<user>")
    id.add("ab", "<user>")
    let known = PianoLogSanitizer(identity: id)
    check(known.sanitize("alice@example.com fe80::3fa9%en0") == "<EMAIL> <IPV6>", "identities inside addresses")
    check(known.sanitize("unit 3FA9 of 张三 on Lab.Net") == "unit <UNIT> of <user> on <SSID>", "identity words")
    check(known.sanitize("piano ab LabXNet 0x13fa90") == "piano ab LabXNet 0x13fa90", "common, short and longer words stay")

    let tail = PianoDiagSources.wholeLines(Data("psk=secretvalue\nstack\n".utf8), limit: 15)
    check(tail == "stack\n", "a bounded read never keeps half a secret")
    // The single-endless-word path must stay linear (PianoLogSanitizer.swift:112), never O(n^2).
    // An absolute wall-clock bound flakes on a loaded CI runner, so assert proportionality instead:
    // quadruple the input and a linear path about quadruples (~4x), a quadratic one about 16x.
    // Best-of-three drops scheduling jitter; a 10x ceiling sits well between 4x and 16x.
    func sanitizeBest(_ repeats: Int) -> Double {
      var best = Double.greatestFiniteMagnitude
      for _ in 0..<3 {
        let word = String(repeating: "ab12", count: repeats)
        let at = Date()
        _ = plain.sanitize(word)
        best = min(best, Date().timeIntervalSince(at))
      }
      return best
    }
    let tN = max(sanitizeBest(500_000), 0.0005)
    let t4N = sanitizeBest(2_000_000)
    check(t4N < tN * 10, "one endless word takes time in proportion (4x input: \(t4N)s vs \(tN)s)")
  }

  static func reports() {
    var inputs = (1...12).map {
      PianoDiagReportInput(fileName: "photolibraryd-2026-12-21-06\(String(format: "%02d", $0)).ips",
                           content: makeIps(proc: "photolibraryd", type: "EXC_BAD_ACCESS", signal: "SIGSEGV", image: "ImageIO", symbol: "encodeInputImage"))
    }
    inputs.append(PianoDiagReportInput(fileName: "WeChat-2026-12-21-0609.ips",
                                       content: makeIps(proc: "WeChat", type: "EXC_CRASH", signal: "SIGABRT", image: "WeChat", symbol: "abort")))
    // The same panic twice, at other addresses and on another CPU.
    inputs.append(PianoDiagReportInput(fileName: "panic-full-2026-12-21-0559.ips", content: makePanic("panic(cpu 0 caller 0xfffffe0012345678): SMMU fault on CB0\nBacktrace")))
    inputs.append(PianoDiagReportInput(fileName: "panic-full-2026-12-21-0700.ips", content: makePanic("panic(cpu 5 caller 0xfffffe0099999999): SMMU fault on CB0\nBacktrace")))
    let summary = PianoDiagCore.summarizeIpsReports(inputs)
    check(summary.totalReports == 15, "all reports counted: \(summary.totalReports)")
    check(summary.panicCount == 2, "both panics counted: \(summary.panicCount)")
    check(summary.titles.count == 3, "three causes: \(summary.titles)")
    check(summary.titles.filter { $0.contains("SMMU fault on CB0") }.count == 1, "one title for the panic: \(summary.titles)")
    check(summary.selectedRawFiles.filter { $0.hasPrefix("photolibraryd") }.count < 12, "not every duplicate goes along")
    // What nearly every report of 1.3.x led with: a note a program files about itself while it goes on, and a daemon of
    // Apple's over its own memory limit. Neither may stand before the crash the user reports, nor take its place in reports/.
    let notes = (1...6).map {
      PianoDiagReportInput(fileName: "ExcUserFault_agent\($0)-2026-12-21-0700.ips",
                           content: "{\"is_simulated\":1,\"bug_type\":\"309\"}\n" + makeIps(proc: "agent\($0)", type: "EXC_GUARD", signal: "", image: "WebKitLegacy", symbol: "initialize").split(separator: "\n", maxSplits: 1)[1])
    }
    let jetsam = PianoDiagReportInput(fileName: "JetsamEvent-2026-12-21-0701.ips", content: """
      {"bug_type":"298"}
      {"processes":[{"name":"WindowServer","rpages":9},{"name":"visualintelligenced","rpages":2,"reason":"per-process-limit"}]}
      """)
    let mixed = PianoDiagCore.summarizeIpsReports(notes + [jetsam, inputs[12]])
    check(mixed.titles == ["WeChat · EXC_CRASH SIGABRT", "visualintelligenced · jetsam per-process-limit"], "the crash leads, notes are no crash: \(mixed.titles)")
    check(mixed.selectedRawFiles.first == "WeChat-2026-12-21-0609.ips", "the crash goes along whole: \(mixed.selectedRawFiles)")
    check(mixed.summaryText.contains("agent1") && mixed.summaryText.contains("the process went on"), "notes stay readable")
    check(PianoDiagCore.summarizeIpsReports(notes).titles.isEmpty, "notes alone are no crash")
    let console = PianoLogRecorder.panicReport(fromConsole: "== PANIC of the previous boot, 532 ms after its start ==\npanic(cpu 1 caller 0x1): SMMU fault on CB0\n== end ==\nother\n")
    check(console != nil && PianoDiagCore.summarizeIpsReports([console!]).panicCount == 1, "a panic from the kept console")
    check(PianoLogRecorder.panicReport(fromConsole: "== the previous boot's last lines ==\npanic is only a word\n") == nil, "a console without one")
  }

  static func sources(_ root: URL, _ tablet: FakeTablet) throws -> PianoDiagSources {
    let reports = root.appendingPathComponent("reports", isDirectory: true)
    try FileManager.default.createDirectory(at: reports, withIntermediateDirectories: true)
    var sources = PianoDiagSources()
    sources.logs = root.appendingPathComponent("logs", isDirectory: true)
    sources.reports = [reports]
    sources.lastConsole = root.appendingPathComponent("console.log")
    sources.penPair = root.appendingPathComponent("PianoPenPair.log")
    sources.sysctl = { tablet[$0] }
    sources.menuInput = { kMenuInput }
    sources.torch = { kTorch }
    sources.touchMode = { tablet["touch-mode"] == "0" ? 0 : 1 }
    sources.hidDevices = { kHidKeyboard }
    sources.backlight = { tablet["backlight"] }
    sources.run = { tool, arguments, _, _ in tablet.run(tool, arguments) }
    sources.version = "1.3.1"
    return sources
  }

  static func make(_ sources: PianoDiagSources) -> PianoLogRecorder {
    PianoLogRecorder(sources: sources, sanitizer: {
      var id = PianoIdentity()
      id.addHostName("Xiaomi-Pad-8-Pro-3fa9")
      id.add("zhangsan", "<user>")
      return PianoLogSanitizer(identity: id)
    })
  }

  static func collect(_ recorder: PianoLogRecorder, note: String = "", contact: String = "", until: Date? = nil) async -> PianoFeedbackBundle {
    await withCheckedContinuation { done in
      recorder.collect(category: .wifi, note: note, contact: contact, until: until) { done.resume(returning: $0) }
    }
  }

  /// The archive as tar(1) reads it: text by name, and the listing.
  static func unpack(_ archive: Data, _ folder: URL) throws -> (files: [String: String], listing: String) {
    try? FileManager.default.removeItem(at: folder)
    try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
    let file = folder.appendingPathComponent("bundle.tar.gz")
    try archive.write(to: file)
    func tar(_ arguments: [String]) throws -> String {
      let process = Process(), pipe = Pipe()
      process.executableURL = URL(fileURLWithPath: "/usr/bin/tar")
      process.arguments = arguments
      process.standardOutput = pipe
      try process.run()
      let data = pipe.fileHandleForReading.readDataToEndOfFile()
      process.waitUntilExit()
      check(process.terminationStatus == 0, "tar \(arguments[0])")
      return String(decoding: data, as: UTF8.self)
    }
    var files: [String: String] = [:]
    for name in try tar(["-tzf", file.path]).split(separator: "\n").map(String.init) { files[name] = try tar(["-xzOf", file.path, name]) }
    return (files, try tar(["-tvzf", file.path]))
  }

  /// A line of the display driver's flip trace, and the trace with the presents N.
  static func flip(_ n: Int) -> String { "#\(n) t=\(n).00000\(n) complete=0.000000 swap=\(n) both base=0000000\(n % 2) flags=LB" }
  static func flips(_ n: ClosedRange<Int>) -> String {
    "flip trace: \(n.count) presents (first #\(n.lowerBound), \(n.upperBound + 1) written), now \(n.upperBound).00000\(n.upperBound) ms; this period: presents=9\n"
      + n.map { flip($0) + "\n" }.joined()
  }

  static func recorder(_ root: URL) async throws {
    let tablet = FakeTablet()
    let sources = try sources(root, tablet)
    func ring(_ name: String) -> [String] {
      ((try? String(contentsOf: sources.logs.appendingPathComponent("ring-\(name).jsonl"), encoding: .utf8)) ?? "").split(separator: "\n").map(String.init)
    }
    let t0 = Date(timeIntervalSince1970: 1_797_000_000)
    for boot in 1...4 {
      tablet["kern.bootsessionuuid"] = "BOOT-\(boot)"
      let recorder = make(sources)
      // Two-second ticks: one line in ten seconds.
      for tick in 0..<(10 * boot) { recorder.record(Sample(), at: t0.addingTimeInterval(Double(1000 * boot + 2 * tick))) }
      if boot == 4 {
        _ = await collect(recorder)   // the ticks above are read before the counter moves
        tablet["machdep.piano_gpu_recovery"] = "recoveries 1 replays 0"
        recorder.record(Sample(), at: t0.addingTimeInterval(9000))
      }
      _ = await collect(recorder)
    }
    check([ring("current").count, ring("prev-1").count, ring("prev-2").count] == [9, 6, 4], "three boots, ten seconds apart: \(ring("current").count) \(ring("prev-1").count) \(ring("prev-2").count)")
    for line in ring("current") { check((try? JSONSerialization.jsonObject(with: Data(line.utf8))) != nil, "a line is JSON: \(line)") }
    let events = try FileManager.default.contentsOfDirectory(atPath: sources.logs.appendingPathComponent("events").path)
    check(events.count == 1 && events[0].hasSuffix("gpu-recovery.txt"), "one GPU recovery kept: \(events)")

    // The ring's limit.
    let current = sources.logs.appendingPathComponent("ring-current.jsonl")
    try Data((String(repeating: "x", count: 99) + "\n").utf8).withUnsafeBytes { line in
      var big = Data(); for _ in 0..<10_485 { big.append(contentsOf: line) }
      try big.write(to: current)
    }
    let recorder = make(sources)
    recorder.record(Sample(), at: t0.addingTimeInterval(20_000))
    _ = await collect(recorder)
    let after = ring("current")
    check(after.count < 10_485 && after.count > 6000 && after[0].count == 99 && after.last!.hasPrefix("{"), "the oldest lines leave, whole: \(after.count)")

    // The recording, with a crash and a counter that moved during it.
    tablet["backlight"] = "backlight-code=900"
    tablet["machdep.piano_dpu_idle_state"] = "state=lit hz=30 target=30 selected_hz=120 display=on"
    tablet[PianoPictureLog.trace] = flips(1...3)
    let start = await withCheckedContinuation { (done: CheckedContinuation<Date, Never>) in recorder.startRepro { done.resume(returning: $0) } }
    tablet["machdep.piano_gpu_recovery"] = "recoveries 2 replays 0"
    tablet["machdep.piano_touch_pen"] = kPenState
    tablet["machdep.piano_bt_links"] = kBtLinks
    for (file, proc) in [("PianoTouchKeyboard-01.ips", "PianoTouchKeyboard"), ("renamed.ips", "SCIM")] {
      try makeIps(proc: proc, type: "EXC_CRASH", signal: "SIGABRT", image: proc, symbol: "privateInput")
        .write(to: sources.reports[0].appendingPathComponent(file), atomically: true, encoding: .utf8)
    }
    try makeIps(proc: "WeChat", type: "EXC_CRASH", signal: "SIGABRT", image: "WeChat", symbol: "abort")
      .write(to: sources.reports[0].appendingPathComponent("WeChat-2026-12-21-0609.ips"), atomically: true, encoding: .utf8)
    try "== PANIC of the previous boot, 532 ms after its start ==\npanic(cpu 1 caller 0x1): SMMU fault on CB0\n== end ==\nandroidboot.serialno=9f8e7d6c\nPianoKeyboard: key report privateInput\nPianoKeyboard: link failed\n"
      .write(to: sources.lastConsole, atomically: true, encoding: .utf8)
    try "2026-12-31T20:00:00.000+0800 [1] end: result=no-pen code=4 in_phase=scan\n".write(to: sources.penPair, atomically: true, encoding: .utf8)
    // The trace goes on to its last presents while the recording runs; one read of them came too late for number 6 and 7.
    try await Task.sleep(for: .seconds(0.7))
    tablet[PianoPictureLog.trace] = flips(2...5)
    try await Task.sleep(for: .seconds(0.7))
    tablet[PianoPictureLog.trace] = flips(8...9)
    tablet["backlight"] = "backlight-code=400"
    recorder.stopRepro()
    let still = await collect(recorder)
    // W-615: "the pointer jumps about" came from a tablet in trackpad mode, and only the name of a device in the log told.
    check(still.summary.contains("\n- 屏幕手指：1 (触控板模式)\n"), "what a finger on the glass does is in the summary")
    // Between the recording and the sending.
    tablet["touch-mode"] = "0"
    tablet["machdep.piano_power_charge"] = "after-the-recording"
    tablet[PianoPictureLog.trace] = flips(10...12)
    let bundle = await collect(recorder, note: "  在 Lab 连不上 z@example.com, 198.51.100.7 ", contact: "小王 zhangsan", until: start.addingTimeInterval(42))
    check(bundle.meta.repro_duration_sec == 42, "42 s: \(bundle.meta.repro_duration_sec)")
    check(bundle.meta.panic_count == 1 && bundle.meta.crash_headlines.count == 2, "crashes in the metadata: \(bundle.meta.crash_headlines)")
    check(bundle.meta.category == "wifi" && bundle.meta.piano_version == "1.3.1" && bundle.meta.macos_build == "26C62", "metadata")
    let (files, listing) = try unpack(bundle.archive, root.appendingPathComponent("unpacked"))
    check(files.count == bundle.files.count && Set(files.keys) == Set(bundle.files.map(\.name)), "tar reads every file: \(files.keys.sorted())")
    check(files["SUMMARY.md"] == bundle.summary, "the summary shown is the summary sent")
    // W-599: a report of a noise had 783 late periods in sysctls.txt, and the summary said nothing of playback.
    check(bundle.summary.contains("\n- 播放：speaker running; hal-late 783 frames 178448\n"), "playback's counters are in the summary")
    // W-614: a pen without power at the dock.
    check(bundle.summary.contains("\n- 触控笔充电位：driver=1 phase=stopped docked=1 attached=0 address=none stop=bus error=-6 chip_answer_ms=none supply_errors=0 bus_errors=4\n"), "why the pen's charger stopped is in the summary: \(bundle.summary)")
    // W-646: recorded in trackpad mode and sent after leaving it: the summary told the mode of the sending alone.
    check(bundle.summary.contains("\n- 屏幕手指：录制开始时 1 (触控板模式)，录制结束时 1 (触控板模式)，现在 0 (直接触摸)\n"), "a finger's mode during the recording: \(bundle.summary)")
    check(!files["repro.txt"]!.contains("after-the-recording") && files["sysctls.txt"]!.contains("after-the-recording"), "T1 is the recording's end, not the sending")
    for name in ["meta.json", "sysctls.txt", "ring-current.jsonl", "ring-prev-1.jsonl", "ring-prev-2.jsonl", "last-console.txt", "pen-pair.txt", "crash-summary.txt", "processes.txt",
                 "repro.txt", "pictures.txt", "log-repro.txt", "reports/WeChat-2026-12-21-0609.ips"] { check(files[name] != nil, "\(name) is there") }
    check(files["repro.txt"]!.contains("recoveries 1") && files["repro.txt"]!.contains("recoveries 2") && files["repro.txt"]!.contains("WeChat-2026"), "what the recording changed")
    let pictures = files["pictures.txt"]!.split(separator: "\n").map(String.init)
    check(pictures.filter { $0.hasPrefix("#") } == [1, 2, 3, 4, 5, 8, 9].map(flip), "every present once, none after the recording's end: \(pictures)")
    check(pictures.contains("-- 2 presents not read"), "presents that left the ring unread are counted")
    // Without their time: on a busy computer the test may change the backlight between the recorder's reads of the trace and of the state.
    check(pictures.compactMap { line in line.range(of: "hz=").map { String(line[$0.lowerBound...]) } } ==
            ["hz=30 target=30 display=on backlight-code=900", "hz=30 target=30 display=on backlight-code=400"],
          "the rate and the backlight, once per change: \(pictures)")
    let everything = files.map { $0.key + "\n" + $0.value }.joined() + String(decoding: try JSONEncoder().encode(bundle.meta), as: UTF8.self)
    check(files["last-console.txt"]!.contains("link failed"), "keyboard hardware diagnostics stay")
    check(files["sysctls.txt"]!.contains("=== piano-menu ===\n" + kMenuInput + "\n"), "the start menu's touch and keyboard result is in the bundle, whole")
    check(files["sysctls.txt"]!.contains("=== PianoTorch ===\n" + kTorch + "\n"), "the flashlight's state and survey are in the bundle, whole")
    check(files["pen-pair.txt"]!.hasPrefix(kPenHid + "\n" + kPenDock + "\n2026-12-31T20:00:00.000+0800 [1] end: result=no-pen"), "the connected pen's identity and report map, whole, then its pairings: \(files["pen-pair.txt"]!)")
    // W-661: a trackpad that did nothing and a finger that could not be added: neither report told what the tablet had.
    check(files["input-devices.txt"] == kHidKeyboard, "the keyboards and trackpads connected, whole: \(files["input-devices.txt"] ?? "-")")
    check(files["touchid.txt"] == kTouchId + "\n", "who answers for the fingerprint, and the sensor's files")
    check(files["gpu-pipelines.txt"] == kPipelines + "\n", "the render pipelines WindowServer could not compile")
    check(files["sysctls.txt"]!.contains(kPenState), "what the pen sent and the panel saw")
    check(files["sysctls.txt"]!.contains(kBtLinks), "how often the pen's link may talk, whole")
    check(files["sysctls.txt"]!.contains(kCoverAuthState), "the cover's authentication state is in the bundle, whole")
    check(PianoLogRecorder.logPredicate.contains("/Input Methods/"), "exclude third-party input method processes")
    // W-510: the display drivers' lines, without the two lines per frame that would fill a recording's log.
    let display = PianoDiagCore.unifiedLogPredicate().components(separatedBy: ") AND NOT (")
    check(display[0].contains("BEGINSWITH \"NativeGopDisplay\"") && display[0].contains("BEGINSWITH \"PianoBacklight\""), "the display drivers' lines")
    // W-546: a report of a noise said nothing about playback.
    check(display[0].contains("BEGINSWITH \"PianoAudio: duplex-obs1\"") && display[0].contains("BEGINSWITH \"PianoAudio: live: \""), "the speaker's lines")
    // W-555: a report of a dark flashlight did not show whether the press had arrived.
    check(display[0].contains("BEGINSWITH \"PianoTorch:\""), "the flashlight's lines")
    // W-618: a report of false clicks on the keyboard cover's trackpad had none of its touches.
    check(display[0].contains("BEGINSWITH \"PianoKeyboard: touch gesture \""), "the cover trackpad's touches, and no key")
    check(display[0].contains("subsystem == \"com.unixnu.piano-touchid\""), "how adding a finger ended")
    // W-646: pointer jumps could not be told from a finger's own way: each contact's line, and who changed the mode when.
    check(display[0].contains("BEGINSWITH \"PianoTouch: contact \"") && display[0].contains("BEGINSWITH \"PianoTouch: mode: \""), "the glass's contacts and mode")
    // W-652: a report of a monitor without a picture had nothing of the USB-C port's display: where it stopped, and each step's time.
    check(display[0].contains("BEGINSWITH \"PianoDp: display: \"") && display[0].contains("BEGINSWITH \"PianoUsbHost: port: \""), "the USB-C display's steps and the port")
    check(PianoLogRecorder.sysctls.contains("machdep.piano_dp_state"), "the USB-C display's state is asked for")
    check(PianoLogRecorder.sysctls.contains("machdep.piano_touch_state"), "the glass's panel, mode and counters are asked for")
    for name in ["play", "owner_stats", "amps"] { check(PianoLogRecorder.sysctls.contains("machdep.piano_audio_" + name), "piano_audio_\(name) is asked for") }
    check(display.contains { $0.hasPrefix("eventMessage BEGINSWITH \"NativeGopDisplay: set_block\"") }, "not a line per refused colour block")
    // W-637: 130 of these a second left 24 s of the last five minutes in a report of a video that stood still.
    check(display.contains { $0.hasPrefix("eventMessage BEGINSWITH \"SID: 0x0 task: \"") }, "not two lines a picture about surface 0")
    for secret in secrets + ["9f8e7d6c", "privateInput", "PianoTouchKeyboard", "renamed.ips"] { check(!everything.lowercased().contains(secret.lowercased()), "\(secret) is in the bundle") }
    check(!listing.contains(NSUserName()) && listing.contains(" 0 "), "no owner in the archive")
    recorder.cancelRepro()
    let dropped = await collect(recorder, note: String(repeating: "x", count: 1992) + " ownerfixture@example.com",
                                contact: String(repeating: "y", count: 73) + " ownerfixture@example.com")
    check(!dropped.summary.contains("owner"), "redact before clipping the note or nickname")
    check(dropped.meta.repro_duration_sec == 0, "a dropped recording is gone")
    check(!dropped.files.contains { $0.name == "pictures.txt" }, "and its pictures")

    // ps must run before the reports are read, or it shows this app's own work. A report written while ps runs is therefore in the bundle.
    nonisolated(unsafe) var early = sources
    early.run = { tool, arguments, _, _ in
      check(qos_class_self() == QOS_CLASS_BACKGROUND, "collecting runs at background priority")
      if tool == "/bin/ps" {
        try? makeIps(proc: "DuringPs", type: "EXC_CRASH", signal: "SIGABRT", image: "DuringPs", symbol: "abort")
          .write(to: early.reports[0].appendingPathComponent("DuringPs-2026-12-31-0001.ips"), atomically: true, encoding: .utf8)
      }
      return tablet.run(tool, arguments)
    }
    let ordered = await collect(make(early))
    check(ordered.meta.crash_headlines.contains { $0.contains("DuringPs") }, "ps before the reports: \(ordered.meta.crash_headlines)")

    // AGENTS.md: a stack tool can panic the tablet.
    for command in tablet.ran {
      check(["/bin/ps", "/usr/bin/vm_stat", "/usr/bin/log"].contains(command[0]) || command == ["/usr/local/bin/piano-pen-pair", "status"] || command == ["/usr/local/libexec/piano-touchid", "state"]
        || command == ["/usr/bin/notifyutil", "-p", "com.unixnu.piano.direct.stats"], "ran \(command)")
      check(command[0] != "/bin/ps" || command.contains { $0.hasSuffix(",comm") }, "ps without arguments of the programs")
    }
  }

  static func size(_ work: URL) throws {
    var generator = SystemRandomNumberGenerator()
    let noise = Data((0..<300_000).map { _ in UInt8.random(in: 0...255, using: &generator) }).base64EncodedString()
    let meta = PianoFeedbackMeta(category: "other", note: "", contact: "", piano_version: "", macos_build: "", ram_tier: "", storage_tier: "", hyperos_base: "",
                                 panic_count: 0, crash_headlines: [], repro_duration_sec: 0)
    let bundle = PianoLogRecorder.pack([("small.txt", "small"), ("large.txt", noise), ("middle.txt", String(noise.prefix(100_000)))], meta: meta, category: .other, states: [], limit: 150_000)
    check(bundle.archive.count <= 150_000, "within the limit")
    check(bundle.files.map(\.name) == ["SUMMARY.md", "meta.json", "small.txt", "middle.txt"], "the largest left: \(bundle.files.map(\.name))")
    check(bundle.summary.contains("large.txt"), "and the summary says so")
    let tiers = [7.4, 11.3, 15.2, 23.1].map { PianoLogRecorder.ramTier(UInt64($0 * 1_073_741_824)) }
    check(tiers == ["8GB", "12GB", "16GB", "24GB"], "memory tiers: \(tiers)")
  }

  @MainActor static func upload(_ root: URL, inbox: String, refusing: String) async throws {
    let tablet = FakeTablet()
    let sources = try sources(root, tablet)
    let desktop = root.appendingPathComponent("Desktop", isDirectory: true)
    try FileManager.default.createDirectory(at: desktop, withIntermediateDirectories: true)
    let recorder = make(sources)
    func model(_ endpoint: String, folders: [URL]? = nil) -> PianoFeedbackModel {
      let model = PianoFeedbackModel(recorder: recorder, send: { await PianoFeedbackClient(endpoint: endpoint).send($0) }, folders: folders ?? [desktop])
      model.category = .wifi
      model.note = "WLAN 断开"
      return model
    }

    let blank = PianoFeedbackModel(recorder: recorder, send: { _ in check(false, "sent without a category"); return nil }, folders: [])
    await blank.submit()
    check(blank.phase == .editing && !blank.ready, "nothing goes out without a category")

    // The preview is the bundle that goes out, and only the button sends.
    nonisolated(unsafe) var sent: [Data] = []
    let previewed = PianoFeedbackModel(recorder: recorder, send: { bundle in sent.append(bundle.archive); return nil }, folders: [desktop])
    previewed.category = .audio
    await previewed.showPreview()
    let shown = previewed.preview!.archive
    check(sent.isEmpty, "a preview sends nothing")
    await previewed.submit()
    check(sent == [shown] && previewed.phase == .sent && previewed.category == nil, "what was shown was sent, once")
    previewed.edit()
    previewed.category = .audio
    previewed.startRecording()
    check(!previewed.ready, "no submit until the baseline is complete and the recording stops")
    while !previewed.recording { try await Task.sleep(for: .milliseconds(5)) }
    check(!previewed.ready, "not while it records")
    previewed.stopRecording()
    check(previewed.ready && previewed.recordedTo != nil, "ready after T1")
    previewed.dropRecording()

    let good = model(inbox)
    await good.submit()
    check(good.phase == .sent, "the inbox took it: \(good.phase)")

    let slow = PianoFeedbackModel(recorder: recorder, send: { await PianoFeedbackClient(endpoint: inbox + "/stall", timeout: 0.5).send($0) }, folders: [desktop])
    slow.category = .wifi
    slow.note = "slow alice@example.com"
    await slow.showPreview()
    let before = slow.preview!.archive
    let sending = Task { await slow.submit() }
    try await Task.sleep(for: .milliseconds(100))
    check(slow.phase == .sending, "main actor responds during a stalled upload")
    await slow.submit()
    await sending.value
    guard case .saved(let first, let reason) = slow.phase else { check(false, "no fallback after timeout"); return }
    check(reason == PianoFeedbackError.offline.text && (try? Data(contentsOf: first)) == before, "saved exactly the sanitized preview on timeout")
    slow.edit()
    await slow.saveToDesktop()
    guard case .saved(let second, _) = slow.phase else { check(false, "manual save"); return }
    check(first != second && FileManager.default.fileExists(atPath: first.path), "separate reports cannot overwrite each other")
    let denied = model("", folders: [root.appendingPathComponent("missing/folder"), sources.logs])
    await denied.submit()
    guard case .saved(let fallback, _) = denied.phase else { check(false, "logs fallback"); return }
    check(fallback.deletingLastPathComponent() == sources.logs, "Desktop inaccessible, saved in logs")

    for (endpoint, reason) in [("", PianoFeedbackError.notConfigured), ("http://feedback.example", .notConfigured), ("http://127.0.0.1:1", .offline), (refusing, .refused(503)),
                               (refusing + "/portal", .offline), (refusing + "/redirect", .refused(302))] {
      let model = model(endpoint)
      await model.submit()
      guard case .saved(let url, let why) = model.phase else { check(false, "\(endpoint): \(model.phase)"); return }
      check(why == reason.text && url.deletingLastPathComponent().lastPathComponent == "Desktop", "\(endpoint): \(why)")
      let saved = try unpack(Data(contentsOf: url), root.appendingPathComponent("saved")).files
      check(saved["SUMMARY.md"]!.contains("WLAN 断开"), "the saved bundle opens")
      model.edit()
      check(model.note == "WLAN 断开" && model.ready, "the form is still filled in")
    }
    let nowhere = model("", folders: [root.appendingPathComponent("missing/folder")])
    await nowhere.submit()
    guard case .failed(let message) = nowhere.phase else { check(false, "must report failure to save"); return }
    check(message.contains(PianoFeedbackError.notConfigured.text) && message.contains("\n"), "reports both failures")
  }
}
