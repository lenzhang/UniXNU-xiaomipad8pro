// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The row "Stylus": the Focus Pen's state from the registry, and the button that has piano-pen-pair pair it. The button is the user's yes: the
// tool then waits for a pen on the tablet's edge and pairs it by itself. Its texts are PenPair.h's (tooling/native/piano-pen-pair).
import AppKit
import IOKit
import SwiftUI

struct PianoPenState: Equatable {
  var connected = false      // PianoPenReports has the pen's reports
  var battery: Int? = nil    // per cent, which the charger reads while the pen lies on it

  var refused = false        // macOS has a pen of Xiaomi's connected, and the pen driver did not take it

  var numbersMissing = false // the touch driver runs without the numbers of this tablet's panel: no pen can write

  static func read() -> PianoPenState {
    var state = readPen()
    state.refused = !state.connected && penIsConnected()
    let touch = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoTouch"))
    guard touch != 0 else { return state }
    defer { IOObjectRelease(touch) }
    // The driver has the property only with the numbers (PianoTouch::publishPen).
    state.numbersMissing = IORegistryEntryCreateCFProperty(touch, "PianoPenScan" as CFString, kCFAllocatorDefault, 0)?.takeRetainedValue() == nil
    return state
  }

  /// A HID device of a pen, by the driver's own rule or by its name (PenKind.h, PenPair.h; piano-pen-pair looks the same way).
  private static func penIsConnected() -> Bool {
    var devices: io_iterator_t = 0
    guard IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOHIDDevice"), &devices) == KERN_SUCCESS else { return false }
    defer { IOObjectRelease(devices) }
    while case let device = IOIteratorNext(devices), device != 0 {
      defer { IOObjectRelease(device) }
      func value(_ key: String) -> Any? { IORegistryEntryCreateCFProperty(device, key as CFString, kCFAllocatorDefault, 0)?.takeRetainedValue() }
      let vendor = value("VendorID") as? Int ?? 0, product = value("ProductID") as? Int ?? 0
      let map = [UInt8](value("ReportDescriptor") as? Data ?? Data())
      if penAccepted(UInt32(truncatingIfNeeded: vendor), UInt32(truncatingIfNeeded: product), map, map.count) || penNamed(value("Product") as? String ?? "") { return true }
    }
    return false
  }

  private static func readPen() -> PianoPenState {
    let reports = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoPenReports"))
    if reports != 0 { IOObjectRelease(reports) }
    let charger = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoPenCharger"))
    guard charger != 0 else { return PianoPenState(connected: reports != 0) }
    defer { IOObjectRelease(charger) }
    let dock = IORegistryEntryCreateCFProperty(charger, "PenCharger" as CFString, kCFAllocatorDefault, 0)?.takeRetainedValue() as? [String: Any]
    return PianoPenState(connected: reports != 0, battery: (dock?["PenSOC"] as? Int).flatMap { (0...100).contains($0) ? $0 : nil })
  }
}

/// What the user wants of the pen's upper and third button (PenButtons.h); the on-screen keyboard's program does it.
enum PianoPenButtons {
  static func write(_ button: PenButton, _ action: PenAction) {
    let app = "com.unixnu.piano.pen" as CFString   // PIANO_PEN_BUTTONS_APP
    let value = action == kPenActionNone ? nil : penActionName(action)?.takeUnretainedValue()
    CFPreferencesSetAppValue(penButtonKey(button).takeUnretainedValue(), value, app)
    CFPreferencesAppSynchronize(app)
    notify_post(PIANO_PEN_BUTTONS_NOTIFY)
  }

  static func title(_ action: PenAction) -> String {
    switch action {
    case kPenActionUndo: PianoL10n.s(en: "Undo", zh: "撤销")
    case kPenActionScreenshot: PianoL10n.s(en: "Open the screenshot tool", zh: "打开截图工具")
    case kPenActionKeyboard: PianoL10n.s(en: "Show or hide the on-screen keyboard", zh: "显示或收起屏幕键盘")
    default: PianoL10n.s(en: "Nothing more", zh: "不另外设置")
    }
  }

  static func note(_ button: PenButton, _ action: PenAction) -> String? {
    switch action {
    case kPenActionUndo: PianoL10n.s(en: "As ⌘Z", zh: "和 ⌘Z 一样")
    case kPenActionScreenshot: PianoL10n.s(en: "As ⇧⌘5", zh: "和 ⇧⌘5 一样")
    case kPenActionKeyboard: nil
    default: button == kPenButtonUpper ? PianoL10n.s(en: "Apps that know the button use it as they like", zh: "认得这个键的应用，自己决定它做什么")
                                       : PianoL10n.s(en: "The button does nothing", zh: "按了没有作用")
    }
  }
}

@MainActor @Observable
final class PianoPenModel {
  private(set) var state = PianoPenState()
  private(set) var actions: [PenAction] = [kPenActionNone, kPenActionNone]   // by PenButton
  private(set) var pairing = false
  private var step: PianoPenText?      // while it runs: what to do or to wait for; after a failure: what was missing
  @ObservationIgnored var read: () -> PianoPenState = PianoPenState.read
  @ObservationIgnored var readAction: (PenButton) -> PenAction = penActionChosen
  @ObservationIgnored var writeAction: (PenButton, PenAction) -> Void = PianoPenButtons.write
  @ObservationIgnored var tool = URL(fileURLWithPath: "/usr/local/bin/piano-pen-pair")
  @ObservationIgnored private let defaults: UserDefaults
  @ObservationIgnored private var process: Process?
  @ObservationIgnored private var quitting: NSObjectProtocol?
  private static let known = "pen.paired"      // macOS keeps the bond; that there is one is remembered here

  struct PianoPenText: Equatable {
    let en: String, zh: String
    init(en: String, zh: String) { (self.en, self.zh) = (en, zh) }
    init(_ t: PenText) { self.init(en: String(cString: t.en), zh: String(cString: t.zh)) }
    var text: String { PianoL10n.s(en: en, zh: zh) }
  }

  init(defaults: UserDefaults = .standard) { self.defaults = defaults }

  func refresh() {
    let now = read()
    if now.connected || now.refused { remember() }
    if now.connected && !pairing { step = nil }
    if state != now { state = now }
    let chosen = [kPenButtonUpper, kPenButtonThird].map(readAction)
    if actions != chosen { actions = chosen }
  }

  func choose(_ button: PenButton, _ action: PenAction) {
    writeAction(button, action)
    refresh()
  }

  /// A tablet that never had a pen has no use for the rows of its buttons.
  var hasButtons: Bool { state.connected || known }

  private func remember() { if !known { defaults.set(true, forKey: Self.known) } }
  private var known: Bool { defaults.bool(forKey: Self.known) }

  /// What the button does: macOS's own pairing with this pen may be there already.
  var verb: String { known ? PianoL10n.s(en: "Pair again", zh: "重新配对") : PianoL10n.s(en: "Pair", zh: "配对") }

  var note: String {
    if let step { return step.text }
    if state.refused { return PianoPenText(penResult(kEndDriver).text).text }
    if state.numbersMissing {
      return PianoL10n.s(en: "The pen cannot write: the numbers of this tablet's screen are missing. Install the update again; if this stays, please report it",
                         zh: "笔还不能书写：缺少这块屏幕的参数。请重新安装一次更新；如果还是这样，请反馈")
    }
    let charge = state.battery.map { PianoL10n.s(en: ", battery \($0)%", zh: "，电量 \($0)%") } ?? ""
    if state.connected { return PianoL10n.s(en: "Connected", zh: "已连接") + charge }
    if known {
      return PianoL10n.s(en: "Paired, not connected", zh: "已配对，没有连接") + charge + PianoL10n.s(en: ". Press a side button; if that does not help, pair again", zh: "。按一下笔的侧键；没有反应就重新配对")
    }
    return PianoL10n.s(en: "Not paired", zh: "未配对") + charge
  }

  /// The one button: Pair, and Cancel while it runs. A pen macOS has connected needs none.
  func press() {
    if let process { process.terminate(); return }
    let p = Process(), input = Pipe(), output = Pipe()
    p.executableURL = tool
    p.arguments = ["pair"]
    p.standardInput = input
    p.standardOutput = output
    p.standardError = FileHandle.nullDevice
    guard (try? p.run()) != nil else {
      step = PianoPenText(en: "The pairing program is not installed. Install the update again", zh: "没有安装配对程序，请重新安装一次更新")
      return
    }
    process = p
    pairing = true
    let pid = p.processIdentifier      // the app that opens next could neither show this run nor cancel it
    quitting = NotificationCenter.default.addObserver(forName: NSApplication.willTerminateNotification, object: nil, queue: nil) { _ in kill(pid, SIGTERM) }
    step = PianoPenText(penPhaseText(kPhaseRadio))
    try? input.fileHandleForWriting.write(contentsOf: Data("y\n".utf8))   // this button is the yes; the end of the input says no to any later question
    try? input.fileHandleForWriting.close()
    let handle = output.fileHandleForReading
    Task.detached { [weak self] in
      var ended = false
      do {
        for try await line in handle.bytes.lines {
          if line.contains(" end: result=") { ended = true }
          await self?.heard(line)
        }
      } catch {}
      p.waitUntilExit()
      await self?.finished(ended)
    }
  }

  private func heard(_ line: String) {
    func word(after mark: String) -> String? {
      line.range(of: mark).map { String(line[$0.upperBound...].prefix { !$0.isWhitespace }) }
    }
    if let name = word(after: " phase: ") {
      for i in 0..<kPhaseEnd.rawValue where String(cString: penPhaseName(PenPhase(i))) == name && PenPhase(i) != kPhaseAsk { step = PianoPenText(penPhaseText(PenPhase(i))) }
    } else if let name = word(after: " end: result=") {
      for i in 0..<kEndCount.rawValue {
        let r = penResult(PenEnd(i))
        if String(cString: r.name) == name { step = [kEndDone, kEndCancelled].contains(PenEnd(i)) ? nil : PianoPenText(r.text) }
      }
    }
    if line.contains(" pairing: bonded") { remember() }
    refresh()
  }

  private func finished(_ ended: Bool) {
    process = nil
    pairing = false
    if let quitting { NotificationCenter.default.removeObserver(quitting) }
    quitting = nil
    if !ended { step = PianoPenText(en: "The pairing program stopped by itself. Please report this", zh: "配对程序自己停止了。请反馈这个问题") }
    refresh()
  }
}

struct PianoPenGroup: View {
  let pen: PianoPenModel

  var body: some View {
    PianoGroup(footer: PianoL10n.s(en: "Xiaomi Focus Pen and Focus Pen Pro. Another system may then have to pair it again.", zh: "支持小米焦点触控笔和焦点触控笔 Pro；配对后，另一个系统里可能要再配一次。")) {
      PianoRowLabel(title: PianoL10n.s(en: "Stylus", zh: "触控笔"), note: pen.note) {
        if pen.pairing { PianoPill(id: "settings.pen.cancel", title: PianoL10n.s(en: "Cancel", zh: "取消")) { pen.press() } }
        else if !pen.state.connected && !pen.state.refused { PianoPill(id: "settings.pen.pair", title: pen.verb, primary: true) { pen.press() } }
      }
    }
    if pen.hasButtons {
      buttons(kPenButtonUpper, "upper", header: PianoL10n.s(en: "The pen's upper button", zh: "笔的上键"),
              footer: PianoL10n.s(en: "On the Focus Pen Pro it is the double tap. The lower button is always the right click.", zh: "焦点触控笔 Pro 是轻点两下。下键一直是右键。"))
      buttons(kPenButtonThird, "third", header: PianoL10n.s(en: "The pen's third button", zh: "笔的第三个键"),
              footer: PianoL10n.s(en: "Only the Focus Pen has it, not the Pro.", zh: "只有焦点触控笔有这个键，Pro 没有。"))
    }
  }

  private func buttons(_ button: PenButton, _ name: String, header: String, footer: String) -> some View {
    PianoGroup(header: header, footer: footer) {
      ForEach(0..<Int(kPenActionCount.rawValue), id: \.self) { i in
        let action = PenAction(UInt32(i))
        if i > 0 { PianoLine() }
        PianoChoiceRow(id: "settings.pen.\(name).\(i)", title: PianoPenButtons.title(action), note: PianoPenButtons.note(button, action),
                       chosen: pen.actions[Int(button.rawValue)] == action) { pen.choose(button, action) }
      }
    }
  }
}
