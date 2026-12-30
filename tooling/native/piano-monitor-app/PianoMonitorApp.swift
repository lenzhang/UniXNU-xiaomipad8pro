/* PianoMonitorApp.swift - the menu-bar monitor: label, popover with sparklines, launch at login.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026, Leo Zhang. All rights reserved.
 *
 * The data side is MonitorCore.swift (the same parsers and sources as piano-top). The app is
 * LSUIElement (no Dock icon) and reads kernel metrics through sysctls and the IORegistry.
 */
import AppKit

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
    let services = PianoServices()
    if let at = args.firstIndex(of: "--onboarding") {
      let stepArg = (at + 1 < args.count && !args[at + 1].hasPrefix("-")) ? args[at + 1] : nil
      services.forceInitialOnboardingStep = PianoOnboardingLaunchPolicy.parseStepArgument(stepArg) ?? .hello
    }
    PianoRunPanel(services)
  }
}
