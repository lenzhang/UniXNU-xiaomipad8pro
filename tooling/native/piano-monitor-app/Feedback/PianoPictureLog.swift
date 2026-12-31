// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
//
// While a reproduction is recorded: every picture the panel was given (the display driver's flip trace, GopFlipTrace.h), and the refresh
// rate and the backlight whenever they change. The trace holds 256 presents, two seconds at 120 Hz: a flicker at the unlock has left it
// long before the user is back in the app and ends the recording. Numbers of surfaces, frames and times only: no picture, no text.
import Foundation

final class PianoPictureLog: @unchecked Sendable {   // every member below is used on `queue` only
  static let trace = "machdep.native_gop_flip_trace"
  private static let maxBytes = 3 * 1024 * 1024

  private let sources: PianoDiagSources
  private let queue = DispatchQueue(label: "com.unixnu.piano-monitor.pictures", qos: .utility)
  private var timer: DispatchSourceTimer?
  private var activity: NSObjectProtocol?
  private var text = "", next: UInt64?, state = ""

  init(sources: PianoDiagSources) { self.sources = sources }

  func start(every seconds: TimeInterval = 0.5) {
    queue.sync {
      end()
      (text, next, state) = ("", nil, "")
      // Behind the lock page this app has no window: App Nap would stretch the timer past the ring.
      activity = ProcessInfo.processInfo.beginActivity(options: .userInitiatedAllowingIdleSystemSleep, reason: "recording a reproduction")
      read()
      let timer = DispatchSource.makeTimerSource(queue: queue)
      timer.schedule(deadline: .now() + seconds, repeating: seconds, leeway: .milliseconds(20))
      timer.setEventHandler { [unowned self] in read() }
      timer.resume()
      self.timer = timer
    }
  }

  func stop() { queue.sync { if timer != nil { read() }; end() } }

  /// What was recorded, until the next start.
  var recorded: String { queue.sync { text } }

  private func end() {
    timer?.cancel()
    timer = nil
    activity.map(ProcessInfo.processInfo.endActivity)
    activity = nil
  }

  private func read() {
    guard let lines = sources.sysctl(Self.trace)?.split(separator: "\n"), let head = lines.first else {
      if text.isEmpty { text = "no \(Self.trace)\n" }
      return
    }
    for line in lines.dropFirst() {
      guard line.hasPrefix("#"), let number = UInt64(line.dropFirst().prefix { $0.isNumber }) else { continue }
      if let next {
        if number < next { continue }
        if number > next { text += "-- \(number - next) presents not read\n" }
      }
      text += line + "\n"
      next = number + 1
    }
    // The first line's "now 8518177.177037 ms" is on the clock of the presents.
    let now = head.range(of: "now ").map { head[$0.upperBound...].prefix { $0 != " " } } ?? "?"
    let rate = (sources.sysctl("machdep.piano_dpu_idle_state") ?? "").split(separator: " ").filter { $0.hasPrefix("hz=") || $0.hasPrefix("target=") || $0.hasPrefix("display=") }
    let newest = (rate.map(String.init) + [sources.backlight() ?? "backlight=-"]).joined(separator: " ")
    if newest != state { text += "-- t=\(now) \(newest)\n" }
    state = newest
    if text.utf8.count > Self.maxBytes { text = PianoDiagSources.wholeLines(Data(text.utf8), limit: Self.maxBytes * 7 / 10) }
  }
}
