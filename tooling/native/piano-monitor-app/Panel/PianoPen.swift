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

  var numbersMissing = false // the touch driver runs without the numbers of this tablet's panel: no pen can write

  static func read() -> PianoPenState {
    var state = readPen()
    let touch = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoTouch"))
    guard touch != 0 else { return state }
    defer { IOObjectRelease(touch) }
    // The driver has the property only with the numbers (PianoTouch::publishPen).
    state.numbersMissing = IORegistryEntryCreateCFProperty(touch, "PianoPenScan" as CFString, kCFAllocatorDefault, 0)?.takeRetainedValue() == nil
    return state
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

@MainActor @Observable
final class PianoPenModel {
  private(set) var state = PianoPenState()
  private(set) var pairing = false
  private var step: PianoPenText?      // while it runs: what to do or to wait for; after a failure: what was missing
  @ObservationIgnored var read: () -> PianoPenState = PianoPenState.read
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
    if now.connected && !defaults.bool(forKey: Self.known) { defaults.set(true, forKey: Self.known) }
    if now.connected && !pairing { step = nil }
    if state != now { state = now }
  }

  var note: String {
    if let step { return step.text }
    if state.numbersMissing {
      return PianoL10n.s(en: "The pen cannot write: the numbers of this tablet's screen are missing. Install the update again; if this stays, please report it",
                         zh: "笔还不能书写：缺少这块屏幕的参数。请重新安装一次更新；如果还是这样，请反馈")
    }
    let charge = state.battery.map { PianoL10n.s(en: ", battery \($0)%", zh: "，电量 \($0)%") } ?? ""
    if state.connected { return PianoL10n.s(en: "Connected", zh: "已连接") + charge }
    if defaults.bool(forKey: Self.known) {
      return PianoL10n.s(en: "Paired, not connected", zh: "已配对，没有连接") + charge + PianoL10n.s(en: ". Press a side button; if that does not help, pair again", zh: "。按一下笔的侧键；没有反应就重新配对")
    }
    return PianoL10n.s(en: "Not paired", zh: "未配对") + charge
  }

  /// The one button: Pair, and Cancel while it runs. A connected pen needs none.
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
    PianoGroup(footer: PianoL10n.s(en: "For the Xiaomi Focus Pen (M80p). Pairing it here may end its pairing with another system.", zh: "用于小米焦点触控笔（M80p）。在这里配对后，它和另一个系统的配对可能会失效。")) {
      PianoRowLabel(title: PianoL10n.s(en: "Stylus", zh: "触控笔"), note: pen.note) {
        if pen.pairing { PianoPill(id: "settings.pen.cancel", title: PianoL10n.s(en: "Cancel", zh: "取消")) { pen.press() } }
        else if !pen.state.connected { PianoPill(id: "settings.pen.pair", title: PianoL10n.s(en: "Pair", zh: "配对"), primary: true) { pen.press() } }
      }
    }
  }
}
