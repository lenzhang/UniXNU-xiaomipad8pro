// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The panel and the settings window as they are drawn, in windows that never come to the screen: every control has its name, is big
// enough for a finger, and does what it says. panel_ui_tests [zh|en DIR [WALLPAPER]]: writes pictures of
// every page and state in that language to DIR instead.
import AppKit
import IOKit
import SwiftUI

func check(_ ok: Bool, _ what: @autoclosure () -> String, line: Int = #line) {
  if !ok { fputs("FAIL line \(line): \(what())\n", stderr); exit(1) }
}

final class Control: ErhaiControl {
  let name: String, title: String
  var on: ErhaiControlState = .off, allowed = true
  init(_ name: String, _ title: String) { (self.name, self.title) = (name, title) }
  override var identifier: String { name }
  override var label: String { title }
  override var state: ErhaiControlState { on }
  override func toggle() { on = on != .off ? .off : allowed ? .on : .needsAuthorization }
}

@MainActor
final class Host: NSObject, @preconcurrency PianoPanelHost {
  let info = PianoAppInfo()
  var bootTargets: [ErhaiBootTarget] = []
  var bootState: PianoBootState?
  var refreshSeconds = 5.0, launchesAtLogin = true
  let controls: [ErhaiControl]
  var flags: Set<UInt> = [], inBar: Set<String> = [], calls: [String] = []

  override init() {
    func t(_ en: String, _ zh: String) -> String { PianoL10n.s(en: en, zh: zh) }
    controls = [Control("auto-rotate", t("Auto-Rotate", "自动旋转")), Control("keep-awake", t("Keep Display On", "保持亮屏")),
                Control("reverse-mouse", t("Reverse Mouse", "鼠标反向")), Control("reverse-trackpad", t("Reverse Trackpad", "触控板反向"))]
    super.init()
    info.macOSLabel = "macOS 27.3"
    info.systemVersion = "v1.3.4"
    info.kernelRelease = "27.3.0"
    let state = PianoBootState()
    state.daemon = true
    state.installed = ["Android", "Ubuntu", "macOS"]
    bootState = state
    bootTargets = ErhaiBootTargetsPresent(ErhaiProfile.load().bootSwitch!, state)
    for flag: ErhaiFlag in [.PianoBarClock, .PianoBarSkin, .ErhaiFlagBarPower] { flags.insert(flag.rawValue) }
  }
  func closePanel() { calls.append("close") }
  func checkForUpdates() { calls.append("check") }
  func askToUpgrade() { calls.append("upgrade") }
  func showChangelog() { calls.append("changelog") }
  var newVersionHeadline: String?
  func open(_ url: URL) { calls.append("open") }
  func quit() { calls.append("quit") }
  func refreshBoot() { calls.append("boot?") }
  func ask(toBoot target: ErhaiBootTarget) { calls.append("boot " + target.identifier) }
  func cancelPendingBoot() { calls.append("cancel") }
  func flag(on flag: ErhaiFlag) -> Bool { flags.contains(flag.rawValue) }
  func setFlag(_ flag: ErhaiFlag, on: Bool) { if on { flags.insert(flag.rawValue) } else { flags.remove(flag.rawValue) } }
  func resetPrefs() { calls.append("reset") }
  func control(inBar control: ErhaiControl) -> Bool { inBar.contains(control.identifier) }
  func setControl(_ control: ErhaiControl, inBar shown: Bool) { if shown { inBar.insert(control.identifier) } else { inBar.remove(control.identifier) } }
}

/// The tablet behind the store: what is written may be refused.
@MainActor
final class Tablet {
  var touch = PianoTouchMode.direct, touchAnswers = true
  var osk = PianoOskLayoutMode.docked, rotate = true, hz = 120.0, refuses: Int?, wanted = 120, penInUse = false, largest = false
  var settings = PowerSettingsSnapshot(ok: true, kernelOk: true, dynamicIsland: true)
  var menuProblem: String?   // piano-update's answer when it cannot write the start menu
  var sample = Sample(), power = ErhaiPowerSample(), thermal = ProcessInfo.ThermalState.nominal
  var lock: [String: Any] = ["authdbEnabled": false, "pinEnabled": false, "patternEnabled": false]
  var native = false
  var pen = PianoPenState()
  let store = PianoControlCenterStore(registerNotifications: false)
  let monitor: MonitorModel
  let services: PianoServices
  let host = Host()
  let page: PianoSettingsModel
  nonisolated(unsafe) static var lockAnswer: [String: Any] = [:]

  init() {
    sample.skinMC = 35200
    sample.battMC = 31000
    sample.clusters = [Cluster(id: 0, nowMhz: 1785, ceilMhz: 3532, perfcapMhz: nil, limitMhz: 3532), Cluster(id: 1, nowMhz: 2380, ceilMhz: 4320, perfcapMhz: nil, limitMhz: 4320)]
    sample.gpu = GpuState(have: true, mhz: 443, capMhz: 1100)
    sample.battery = BatteryState(netMw: 40, inputMw: 5400, loadMw: 5360)
    power.valid = true; power.batteryInstalled = true; power.online = true; power.percent = 97
    power.healthValid = true; power.healthPct = 99; power.cyclesValid = true; power.cycleCount = 41
    nonisolated(unsafe) var me: Tablet!
    monitor = MonitorModel(readSample: { MainActor.assumeIsolated { me?.sample ?? Sample() } },
                           readSettings: { MainActor.assumeIsolated { me?.settings ?? PowerSettingsSnapshot() } },
                           writeSetting: { key, value in MainActor.assumeIsolated { me.write(key, value) } },
                           writeSlowly: { key, value in
                             try? await Task.sleep(for: .milliseconds(250))
                             return await MainActor.run { me.menuProblem.map { PowerSettingsSnapshot(error: $0) } ?? me.write(key, value) }
                           },
                           session: MonitorSession(), workspace: NotificationCenter(), lockNotifications: NotificationCenter())
    services = PianoServices(monitor: monitor, store: store)
    page = PianoSettingsModel(store: store, monitor: monitor, lock: PianoTouchLockModel(send: { _ in
      PianoTouchLockStatus(Tablet.lockAnswer).map { .status($0) } ?? .noService
    }, native: ({ MainActor.assumeIsolated { me.native } }, { on in MainActor.assumeIsolated { me.native = on }; return true }), defaults: UserDefaults(suiteName: "w445-panel-ui")!),
                              face: PianoFaceModel(read: { PianoFaceStatus(Tablet.lockAnswer) }), pen: PianoPenModel(defaults: UserDefaults(suiteName: "w481-panel-pen")!))
    UserDefaults(suiteName: "w481-panel-pen")!.removePersistentDomain(forName: "w481-panel-pen")
    me = self
    page.host = host
    page.pen.read = { [unowned self] in pen }
    page.pen.tool = URL(fileURLWithPath: "/nonexistent/piano-pen-pair")
    services.host = host
    page.readPack = { $0 == .metal ? PianoPackInfo(installed: true, detail: "v1.3.4 · ABI 6") : PianoPackInfo(detail: PianoL10n.s(en: "Not installed", zh: "未安装")) }
    store.readTouchMode = { [unowned self] in touch }
    store.writeTouchMode = { [unowned self] in if touchAnswers { touch = $0 } }
    store.readOskMode = { [unowned self] in osk }
    store.writeOskMode = { [unowned self] in osk = $0 }
    store.lowerOsk = {}
    store.readAutoRotate = { [unowned self] in rotate }
    store.writeAutoRotate = { [unowned self] in rotate = $0 }
    store.readRate = { [unowned self] _ in hz }
    store.readLowered = { [unowned self] hz in
      PianoProMotionCore.lowered(measuredHz: hz, chosenHz: 144, rows: largest ? 2403 : 2136, mostRows: 2307, penInUse: penInUse)
    }
    store.readRates = { [.power60, .smooth90, .balanced120, .max144] }
    store.applyRate = { [unowned self] p in wanted = p.rawValue; if refuses != p.rawValue { hz = Double(p.rawValue) }; return true }
    store.rateRefused = { [unowned self] p in refuses == p.rawValue }
    store.readSmoothFirst = { false }
    store.writeSmoothFirst = { _ in true }
    store.onSetTorchLevel = { [unowned self] ma in store.torchLevelMa = ma }
    store.answerTime = .milliseconds(60)
    services.setPanelOpen(true)   // reads everything once
    services.setPanelOpen(false)
    RunLoop.current.run(until: Date(timeIntervalSinceNow: 0.2))   // the home server's answer: this Mac has no torch, so that comes after it
    host.calls = []
    store.torchAvailable = true
    store.torchChoiceMa = 100
    store.refreshLocalControls()
    monitor.refreshPowerSettings()
    read()
  }

  func write(_ key: String, _ value: String) -> PowerSettingsSnapshot {
    switch key {
    case "LidCloseOnBattery": settings.lidSleepOnBattery = value == "sleep"
    case "PowerKeyShortPress": settings.powerKeyDisplayOff = value == "displayOff"
    case "AutomaticBrightness": settings.autoBrightness = value == "on"
    case "ChargeLimit": settings.chargeLimit = value == "on"
    case "DynamicIsland": settings.dynamicIsland = value == "on"
    default: settings.autoDeepSleep = value == "on"
    }
    return settings
  }

  /// One round of readings, as main.m makes them.
  func read() {
    var s = PianoSamples()
    s.cpu = ErhaiCpuSample(valid: true, totalPercent: 18, userPercent: 11, systemPercent: 7)
    s.memory.valid = true; s.memory.totalBytes = 16 << 30; s.memory.usedBytes = 9 << 30
    s.power = power
    s.thermal = thermal
    store.reading = PianoReading(sample: sample, samples: s, hz: hz)
  }
}

// MARK: - A view in a window nobody sees

final class KeyWindow: NSWindow {   // text and controls draw as in the front window
  override var isKeyWindow: Bool { true }
  override var isMainWindow: Bool { true }
  override var canBecomeKey: Bool { true }
}

@MainActor
final class Stage {
  let window: NSWindow
  let view: NSView

  init(_ content: some View, _ size: CGSize?, dark: Bool = false) {
    let host = NSHostingView(rootView: content)
    if size != nil { host.sizingOptions = [] }   // as in the app's window: the content does not size it
    let size = size ?? host.fittingSize
    window = KeyWindow(contentRect: NSRect(origin: .init(x: -9000, y: -9000), size: size), styleMask: .borderless, backing: .buffered, defer: false)
    window.isReleasedWhenClosed = false
    window.appearance = NSAppearance(named: dark ? .darkAqua : .aqua)
    window.contentView = host
    host.frame = NSRect(origin: .zero, size: size)
    view = host
    settle()
  }

  func settle(_ seconds: Double = 0.12) {
    view.layoutSubtreeIfNeeded()
    RunLoop.current.run(until: Date(timeIntervalSinceNow: seconds))
    view.layoutSubtreeIfNeeded()
  }

  struct Node { let element: NSAccessibilityElement; let id: String; let role: String; let label: String; let size: CGSize; let enabled: Bool; let on: Bool }

  func nodes() -> [Node] {
    var found: [Node] = []
    func walk(_ any: Any, _ depth: Int) {
      guard depth < 80, let object = any as? NSObject, object.responds(to: #selector(NSAccessibilityProtocol.accessibilityChildren)) else { return }
      let e = unsafeBitCast(object, to: NSAccessibilityElement.self)   // SwiftUI's own class answers the same messages
      let role = e.accessibilityRole()?.rawValue ?? ""
      let value = e.accessibilityValue()
      found.append(Node(element: e, id: e.accessibilityIdentifier() ?? "", role: role, label: e.accessibilityLabel() ?? "", size: e.accessibilityFrame().size,
                        enabled: e.isAccessibilityEnabled(), on: e.isAccessibilitySelected() || (value as? NSNumber)?.boolValue ?? false))
      for child in e.accessibilityChildren() ?? [] { walk(child, depth + 1) }
    }
    walk(view, 0)
    return found
  }

  func node(_ id: String, line: Int = #line) -> Node {
    let all = nodes()
    guard let n = all.first(where: { $0.id == id }) else { check(false, "\(id) is not there: \(all.map(\.id).filter { !$0.isEmpty })", line: line); fatalError() }
    return n
  }

  func press(_ id: String, line: Int = #line) {
    check(node(id, line: line).element.accessibilityPerformPress(), "\(id) cannot be pressed", line: line)
    settle()
  }

  func picture(_ url: URL) { try! drawn().representation(using: .png, properties: [:])!.write(to: url) }

  func drawn() -> NSBitmapImageRep {
    settle(0.35)
    let size = view.bounds.size
    let rep = NSBitmapImageRep(bitmapDataPlanes: nil, pixelsWide: Int(size.width) * 2, pixelsHigh: Int(size.height) * 2, bitsPerSample: 8, samplesPerPixel: 4,
                               hasAlpha: true, isPlanar: false, colorSpaceName: .deviceRGB, bytesPerRow: 0, bitsPerPixel: 0)!
    rep.size = size
    view.cacheDisplay(in: view.bounds, to: rep)
    return rep
  }
}

/// The window server draws glass; a picture made without it loses everything below the glass. The build script
/// renames that one call in the keys of the lock screen (piano-unlock/Plugin), so that they are flat here.
extension View {
  func flatGlass(_ glass: Glass, in shape: some Shape) -> some View { background(.white.opacity(0.16), in: shape) }
}

@main
struct PanelUITests {
  /// Every named control can be hit with a finger.
  @MainActor static func fingers(_ stage: Stage, _ place: String, atLeast count: Int) {
    let controls = stage.nodes().filter { !$0.id.isEmpty && ["AXButton", "AXCheckBox"].contains($0.role) }
    check(controls.count >= count, "\(place): \(controls.count) controls, \(controls.map(\.id))")
    for c in controls { check(c.size.height >= 44 && c.size.width >= 44, "\(place): \(c.id) is \(c.size)") }
    check(Set(controls.map(\.id)).count == controls.count, "\(place): a name twice in \(controls.map(\.id).sorted())")
  }

  @MainActor static func main() {
    _ = NSApplication.shared
    NSApp.setActivationPolicy(.prohibited)
    NSApp.accessibilitySetValue(true, forAttribute: NSAccessibility.Attribute(rawValue: "AXEnhancedUserInterface"))   // SwiftUI makes its tree of controls only for a reader
    PianoL10n.overrideIsChinese = true
    let arguments = CommandLine.arguments
    if arguments.count > 2 {
      PianoL10n.overrideIsChinese = arguments[1] == "zh"
      return Pictures(folder: URL(fileURLWithPath: arguments[2]), wallpaper: arguments.count > 3 ? NSImage(contentsOfFile: arguments[3]) : nil).all(arguments[1])
    }
    panel()
    pages()
    pen()
    lockPage()
    clock()
    readings()
  }

  @MainActor static func panel() {
    let t = Tablet(), store = t.store
    var opened: [PianoSettingsSection?] = []
    store.onOpenSettings = { opened.append($0) }
    let s = Stage(PianoPanelView(store: store), nil)
    check(s.view.bounds.size == PianoPanelView.size, "the panel is \(s.view.bounds.size)")
    fingers(s, "panel", atLeast: 8)

    // Trackpad mode: off is grey; on says how to come back, and only until the panel opens again
    check(!s.node("tile.touchMode").on && s.node("tile.touchMode").label.contains("手指直接点"), s.node("tile.touchMode").label)
    s.press("tile.touchMode")
    check(t.touch == .trackpad && s.node("tile.touchMode").on && s.node("tile.touchMode").label.contains("四指双击屏幕可以切换回来"), s.node("tile.touchMode").label)
    store.panelOpens()
    s.settle()
    check(s.node("tile.touchMode").label.contains("手指移动指针"), "after the next opening: " + s.node("tile.touchMode").label)
    s.press("tile.touchMode")
    t.touchAnswers = false
    s.press("tile.touchMode")
    s.settle(0.25)
    check(!s.node("tile.touchMode").on && s.node("tile.touchMode").label.contains("触屏没有回应"), "refused: " + s.node("tile.touchMode").label)
    t.touchAnswers = true

    // Keyboard and refresh rate: a page of rows, chosen and back; the header stays
    s.press("tile.keyboard")
    check(s.nodes().contains { $0.id == "panel.status" } && !s.nodes().contains { $0.id == "tile.torch" } && s.node("osk.0").on, "the keyboard's page")
    fingers(s, "keyboard page", atLeast: 5)
    s.press("osk.2")
    check(t.osk == .floating && s.node("tile.keyboard").label.contains("悬浮"), s.node("tile.keyboard").label)
    s.press("tile.rate")
    fingers(s, "rate page", atLeast: 6)
    s.press("panel.back")
    s.press("tile.rate")
    s.press("rate.60")
    s.settle(0.2)
    check(t.hz == 60 && s.node("tile.rate").label.contains("60 Hz"), s.node("tile.rate").label)
    t.refuses = 144
    s.press("tile.rate")
    s.press("rate.144")
    s.settle(0.2)
    check(s.node("tile.rate").label.contains("屏幕不接受 144 Hz") && store.refreshPreset == .power60, "refused: " + s.node("tile.rate").label)
    s.press("tile.rate")
    store.panelOpens()
    s.settle()
    check(s.node("tile.rate").label.contains("60 Hz"), "the panel opens on its first page, with the rate in force")

    // The pen has a panel set to 144 at 120: the tile says why, the choice stays 144 and its row does nothing
    (t.refuses, t.hz, t.penInUse) = (0, 120, true)
    store.refreshLocalControls()
    s.settle()
    check(s.node("tile.rate").label.contains("用触控笔时为 120 Hz") && store.refreshPreset == .max144, "the pen: " + s.node("tile.rate").label)
    s.press("tile.rate")
    check(s.node("rate.144").on && !s.node("rate.120").on, "the pen: 144 stays chosen")
    t.wanted = 0
    s.press("rate.144")
    s.settle(0.2)
    check(t.wanted == 0 && t.hz == 120, "the pen: 144 is chosen already")
    (t.hz, t.penInUse) = (144, false)
    store.refreshLocalControls()
    s.settle()
    check(s.node("tile.rate").label.contains("144 Hz") && store.rateLowered == nil, "the pen is put away: " + s.node("tile.rate").label)
    // The largest size has it at 120: the tile never says 144, and says the size, with the pen in use too
    for pen in [false, true] {
      (t.hz, t.largest, t.penInUse) = (120, true, pen)
      store.refreshLocalControls()
      s.settle()
      let says = s.node("tile.rate").label
      check(says.contains("当前显示大小下为 120 Hz") && !says.contains("144") && store.refreshPreset == .max144, "the size: " + says)
    }
    s.press("tile.rate")
    t.wanted = 0
    s.press("rate.144")
    s.settle(0.2)
    check(t.wanted == 0 && t.hz == 120, "the size: 144 is chosen already")
    (t.hz, t.largest, t.penInUse) = (144, false, false)
    store.refreshLocalControls()
    s.settle()
    check(s.node("tile.rate").label.contains("144 Hz") && store.rateLowered == nil, "another size: " + s.node("tile.rate").label)

    // The other tiles; the panel stays open for all of them
    s.press("tile.autoRotate")
    check(!t.rotate && !s.node("tile.autoRotate").on, "auto-rotate")
    s.press("tile.keepAwake")
    check(t.host.controls[1].state == .on && s.node("tile.keepAwake").label.contains("屏幕不会自己关"), s.node("tile.keepAwake").label)
    // A press without light says why, in one line; the tile can always be pressed
    let light = store.onSetTorchLevel
    store.torchAvailable = false
    store.onSetTorchLevel = { [unowned t] in t.services.setTorchLevel($0) }   // the real one: this Mac has no torch driver
    s.settle(); s.press("tile.torch")
    check(store.torchLevelMa == 0 && s.node("tile.torch").label.contains("手电筒驱动没有运行"), s.node("tile.torch").label)
    store.panelOpens(); s.settle()
    check(!s.node("tile.torch").label.contains("驱动"), "the reason goes with the next look")
    store.torchAvailable = true
    store.onSetTorchLevel = light
    s.settle()
    for (state, said) in [("unavailable: the flash APID belongs to another execution environment (owner EE is not 0): the arbiter refuses our writes", "暂不支持这台平板的手电筒，请提交反馈"),
                          ("unavailable: SUBTYPE is not 0x07: not the four-channel layout this driver knows", "暂不支持这台平板的手电筒，请提交反馈"),
                          ("unavailable: the flash module is not in the SPMI arbiter's APID map", "暂不支持这台平板的手电筒，请提交反馈"),
                          ("unavailable: not the SPMI arbiter v7 this driver knows", "暂不支持这台平板的手电筒，请提交反馈"),
                          ("unavailable: the module did not answer the identity read", "手电筒芯片没有回应，请重启平板"), ("unavailable: no write channel", "手电筒芯片没有回应，请重启平板"),
                          ("starting", "手电筒还没有准备好，请稍后再试"),
                          ("off (a write or its read-back failed)", "手电筒芯片没有接受命令，请再按一次"), ("off unconfirmed (system sleep)", "手电筒芯片没有接受命令，请再按一次"),
                          ("off (console user changed)", "现在是另一个用户在使用屏幕"),
                          ("off (the module's over-temperature bits)", "手电筒过热，请过几分钟再试"), ("off (a channel's short-circuit bit)", "手电筒芯片报告短路，已关灯"), ("off (system sleep)", "灯没有亮，请再按一次"), ("off (asked)", "灯没有亮，请再按一次")] {
      check(PianoTorchAnswer.problem(result: KERN_SUCCESS, state: state) == said, "\(state): \(PianoTorchAnswer.problem(result: KERN_SUCCESS, state: state))")
    }
    // Lit by the registers and dark to the eye: only the chip's open circuit is worth a line
    check(PianoTorchAnswer.warning(state: "on 100 mA (2 x 50 mA, itarget 9), off in 299 s; the module reports OPEN LOW-SUPPLY") == "已打开，但芯片检测不到灯珠", "open")
    for state in [nil, "on 100 mA (2 x 50 mA, itarget 9), off in 300 s", "on 100 mA (2 x 50 mA, itarget 9); the module reports CURRENT-LIMIT", "off (asked)"] {
      check(PianoTorchAnswer.warning(state: state) == nil, state ?? "no state")
    }
    check(PianoTorchAnswer.problem(result: kIOReturnNotPrivileged, state: "off") == "现在是另一个用户在使用屏幕", "privilege")
    check(PianoTorchAnswer.problem(result: kIOReturnUnsupported, state: "unavailable: read-only survey (piano-torch=1)") == "启动参数关掉了手电筒", "boot argument")
    s.press("tile.torch")
    check(store.torchLevelMa == 100 && s.node("tile.torch").label.contains("已打开"), "torch")
    fingers(s, "panel with the light on", atLeast: 9)
    check(t.host.calls.isEmpty, "a tile closed the panel: \(t.host.calls)")
    // What leads elsewhere closes it first, and opens the page that was asked for
    s.press("tile.torchLevels"); s.press("panel.status"); s.press("panel.settings")
    check(opened == [.display, .energy, nil] && t.host.calls == ["close", "close", "close"], "\(opened) \(t.host.calls)")
    store.showUpdateAnswer(.available("1.3.5"))
    s.settle()
    check(s.node("panel.settings").label.contains("有新版本 v1.3.5"), s.node("panel.settings").label)
    s.press("panel.settings")
    check(opened.last == .help, "a new version leads to the updates")
    print("PASS panel: names, sizes, read-back, refusals, sub-pages, what closes it")
  }

  @MainActor static func pages() {
    let t = Tablet(), page = t.page, host = t.host
    var closed = 0
    let s = Stage(PianoSettingsView(model: page, store: t.store) { closed += 1 }, PianoSettingsView.size)
    // How many controls each page has; the list at the left has 8 and the close button is one more.
    let own: [PianoSettingsSection: Int] = [.touch: 8, .display: 10, .energy: 2, .cover: 8, .boot: 4, .help: 9, .bar: 21]
    for section in PianoSettingsSection.allCases where section != .lock {
      s.press("settings.tab.\(section.rawValue)")
      check(page.section == section && s.node("settings.tab.\(section.rawValue)").on, "\(section)")
      fingers(s, "\(section)", atLeast: 9 + own[section]!)
    }
    s.press("settings.close")
    check(closed == 1, "close")

    page.section = .touch; s.settle()
    s.press("settings.touch.trackpad"); check(t.touch == .trackpad && s.node("settings.touch.trackpad").on, "trackpad row")
    s.press("settings.osk.1"); check(t.osk == .split, "keyboard row")
    s.press("settings.reverseMouse"); check(host.controls[2].state == .on && s.node("settings.reverseMouse").on, "reverse mouse")
    check(!s.nodes().contains { $0.id == "settings.allowScroll" }, "nothing is missing")
    // Without the permission: the switch shows the choice, a line says what is missing, and a second press takes the choice back.
    let trackpad = host.controls[3] as! Control
    trackpad.allowed = false
    s.press("settings.reverseTrackpad")
    check(s.node("settings.reverseTrackpad").on && s.node("settings.reverseTrackpad").label.contains("还没有生效") && !s.node("settings.reverseMouse").label.contains("还没有生效"), "chosen, not allowed")
    host.calls = []; s.press("settings.allowScroll"); check(host.calls == ["open"], "the way to the permission: \(host.calls)")
    s.press("settings.reverseTrackpad")
    check(trackpad.state == .off && !s.node("settings.reverseTrackpad").on && !s.nodes().contains { $0.id == "settings.allowScroll" }, "taken back")
    page.section = .display; s.settle()
    t.store.toggleTorch()
    s.press("torch.200"); check(t.store.torchLevelMa == 200 && s.node("torch.200").on, "a light that is on follows the level")
    s.press("settings.rate.90"); s.settle(0.2); check(t.hz == 90 && s.node("settings.rate.90").on, "rate row")
    // Why the panel runs at 120: the size before the pen, and nothing once neither holds
    for (largest, pen, says) in [(true, true, "当前显示大小下为 120 Hz"), (false, true, "用触控笔时为 120 Hz"), (false, false, "")] {
      (t.hz, t.largest, t.penInUse) = (120, largest, pen)
      t.store.refreshLocalControls(); s.settle()
      let notes = s.nodes().map { ($0.element.accessibilityValue() as? String) ?? $0.label }.filter { $0.contains("下为 120 Hz") || $0.contains("时为 120 Hz") }
      check(says.isEmpty ? notes.isEmpty && s.node("settings.rate.120").on : notes.count == 1 && notes[0].hasPrefix(says) && s.node("settings.rate.144").on, "why 120: \(notes)")
    }
    // The Dynamic Island: kept for the next start; the row waits while the start menu is written, and says what comes or why not.
    func says(_ text: String) -> Bool { s.nodes().contains { (($0.element.accessibilityValue() as? String) ?? $0.label).contains(text) } }
    t.store.islandShown = true; s.settle()
    check(s.node("settings.island").on && s.node("settings.island").enabled && says("下次重启后生效") && !says("重启平板后"), "on, as this start has it")
    s.press("settings.island")
    check(t.store.islandBusy && !s.node("settings.island").enabled && t.settings.dynamicIsland == true, "the start menu is being written")
    s.settle(0.5)
    check(t.settings.dynamicIsland == false && !s.node("settings.island").on && s.node("settings.island").enabled && says("已关闭，重启平板后灵动岛消失"), "off from the next start on")
    s.press("settings.island"); s.settle(0.5)
    check(s.node("settings.island").on && !says("重启平板后"), "back to what this start has: nothing to restart for")
    for (answer, why) in [("piano-update: an update is being prepared: try again afterwards", "正在准备更新"), ("piano-update: the boot menu could not be written", "启动菜单没能写入")] {
      t.menuProblem = answer
      s.press("settings.island"); s.settle(0.5)
      check(t.settings.dynamicIsland == true && s.node("settings.island").on && says(why), "not kept: \(why)")
    }
    t.menuProblem = nil
    t.store.islandOn = nil; s.settle()
    check(!s.node("settings.island").enabled, "no service, or an older one: greyed out")
    t.store.islandOn = true
    page.section = .bar; s.settle()
    check(says("灵动岛旁边放不下"), "what goes first is said")
    page.section = .energy; s.settle()
    var copied = ""
    page.copy = { copied = $0 }
    s.press("telemetry.copy")
    check(copied.hasPrefix("Device: Xiaomi Pad 8 Pro") && copied.contains("97%") && copied.contains("v1.3.4"), copied)
    s.press("settings.toCover"); check(page.section == .cover, "the row at the end leads to the cover's page")
    s.press("panel.lid.displayOff"); check(!t.settings.lidSleepOnBattery && s.node("panel.lid.displayOff").on, "cover")
    s.press("panel.key.sleep"); check(!t.settings.powerKeyDisplayOff && s.node("panel.key.sleep").on, "power key")
    s.press("tile.chargeLimit"); check(t.settings.chargeLimit && s.node("tile.chargeLimit").on, "80%")
    s.press("tile.deepSleep"); check(!t.settings.autoDeepSleep && !s.node("tile.deepSleep").on, "deep sleep")
    s.press("tile.autoBrightness"); check(!t.settings.autoBrightness, "brightness")
    host.calls = []; s.press("panel.lockSettings"); check(host.calls == ["open"], "macOS's own lock screen settings")
    t.store.powerSettingsAvailable = false; t.store.chargeLimitAvailable = false; s.settle()
    check(!s.node("tile.chargeLimit").enabled && !s.node("panel.lid.sleep").enabled, "no service: greyed out")
    page.section = .boot; s.settle()
    host.calls = []
    for name in ["android", "ubuntu", "macos", "fastboot"] { s.press("panel.boot.\(name)") }
    check(host.calls == ["boot android", "boot ubuntu", "boot macos", "boot fastboot"], "\(host.calls)")
    check(!s.nodes().contains { $0.id == "panel.boot.cancelPending" }, "nothing is pending")
    host.bootState!.pending = "HyperOS"; page.hostChanged(); s.settle()
    s.press("panel.boot.cancelPending"); check(host.calls.last == "cancel", "cancel")
    host.bootTargets = []; page.hostChanged(); s.settle()
    check(!s.nodes().contains { $0.id.hasPrefix("panel.boot.android") }, "no service, no rows")
    page.section = .help; s.settle()
    host.calls = []
    s.press("panel.update"); s.press("menu.showChangelog"); s.press("panel.upgrade")
    check(host.calls == ["check", "changelog", "upgrade"], "\(host.calls)")
    // A new version: its number, its headline, and one button beside the other in place of the row. Also on the smallest window, in both languages.
    host.newVersionHeadline = "窗口更流畅 · 安装更可靠"
    t.store.showUpdateAnswer(.available("1.3.5")); s.settle(); s.press("panel.update"); check(host.calls.last == "upgrade", "a found version is offered")
    fingers(s, "help with a new version", atLeast: 9 + own[.help]!)
    s.press("menu.showChangelog"); check(host.calls.last == "changelog" && s.node("menu.showChangelog").label == "看更新内容", "what is new is one tap away")
    check(s.nodes().contains { (($0.element.accessibilityValue() as? String) ?? $0.label).contains("新版本 v1.3.5") } &&
          s.nodes().contains { (($0.element.accessibilityValue() as? String) ?? $0.label).contains("窗口更流畅 · 安装更可靠") }, "number and headline")
    for zh in [true, false] {
      PianoL10n.overrideIsChinese = zh
      let small = Stage(PianoSettingsView(model: page, store: t.store) {}, CGSize(width: 784, height: 488))
      let up = small.node("panel.update").element.accessibilityFrame(), new = small.node("menu.showChangelog").element.accessibilityFrame()
      check(abs(up.midY - new.midY) < 1 && up.maxX < new.minX && new.maxX < small.window.frame.maxX - 24, "\(up) beside \(new)")
    }
    PianoL10n.overrideIsChinese = true
    var windows: [String] = []
    page.openFeedback = { windows.append("feedback") }; page.openGuide = { windows.append("guide") }
    s.press("panel.report"); s.press("panel.guide"); check(windows == ["feedback", "guide"], "\(windows)")
    s.press("packs.metal"); check(copied == "sudo piano-update install --pack directmetal", copied)
    s.press("packs.inference"); check(copied == "sudo piano-update install --pack directinfer", copied)
    page.section = .bar; s.settle()
    s.press("cust.bar.memory"); check(host.flag(on: .ErhaiFlagBarMemory) && s.node("cust.bar.memory").on, "a flag")
    s.press("cust.refresh.10"); check(host.refreshSeconds == 10 && s.node("cust.refresh.10").on && !s.node("cust.refresh.5").on, "refresh")
    s.press("cust.place.bar.keep-awake"); check(host.inBar == ["keep-awake"], "own icon")
    s.press("cust.launchAtLogin"); check(!host.launchesAtLogin, "login")
    host.calls = []; s.press("cust.reset"); s.press("menu.quitApp"); check(host.calls == ["reset", "quit"], "\(host.calls)")
    print("PASS window: 7 pages, every row pressed and read back, sizes")
  }

  /// The row "Stylus" with a pairing program that a shell script stands for: it wants the yes and prints piano-pen-pair's lines.
  @MainActor static func pen() {
    let t = Tablet(), page = t.page
    page.section = .touch
    let s = Stage(PianoSettingsView(model: page, store: t.store) {}, PianoSettingsView.size)
    func has(_ id: String) -> Bool { s.nodes().contains { $0.id == id } }
    func text() -> String { s.nodes().map { "\($0.label) \($0.element.accessibilityValue() as? String ?? "")" }.joined(separator: "\n") }
    func says(_ words: String, line: Int = #line) {
      let end = Date(timeIntervalSinceNow: 5)
      while !text().contains(words) && Date() < end { s.settle(0.05) }
      check(text().contains(words), "'\(words)' is not in \(text())", line: line)
    }
    func tool(_ body: String) {
      let url = FileManager.default.temporaryDirectory.appendingPathComponent("pen-tool-\(UUID().uuidString)")
      try! ("#!/bin/sh\nsay() { echo \"2026-12-31T20:00:00.000+0800 [1] $1\"; }\n[ \"$1\" = pair ] && read a && [ \"$a\" = y ] || exit 9\nread b && exit 9\n" + body).write(to: url, atomically: true, encoding: .utf8)
      try! FileManager.default.setAttributes([.posixPermissions: 0o755], ofItemAtPath: url.path)
      page.pen.tool = url
    }
    page.pen.refresh()
    says("未配对")
    fingers(s, "touch page", atLeast: 9 + 8)
    s.press("settings.pen.pair"); says("没有安装配对程序")
    check(has("settings.pen.pair"), "it can be tried again")

    tool("trap 'say \"end: result=cancelled code=6\"; exit 143' TERM\nsay 'phase: radio limit=20'\nsay 'phase: dock limit=120'\nwhile :; do sleep 0.05; done\n")
    s.press("settings.pen.pair"); says("把笔吸到平板边上")
    check(has("settings.pen.cancel") && !has("settings.pen.pair"), "one button: it cancels now")
    s.press("settings.pen.cancel"); says("未配对")
    check(has("settings.pen.pair") && !page.pen.pairing, "cancelled")
    s.press("settings.pen.pair"); says("把笔吸到平板边上")
    NotificationCenter.default.post(name: NSApplication.willTerminateNotification, object: nil)
    for _ in 0..<100 where page.pen.pairing { s.settle(0.05) }
    check(!page.pen.pairing && text().contains("未配对"), "the app that quits takes its pairing along")

    tool("say 'phase: scan limit=120'\nsay 'end: result=no-pen code=4 in_phase=scan'\nexit 4\n")
    s.press("settings.pen.pair"); says("蓝牙没有收到这支笔")
    tool("say 'phase: scan limit=120'\nkill -9 $$\n")
    s.press("settings.pen.pair"); says("配对程序自己停止了")

    tool("say 'phase: pair limit=40'\nsay 'end: result=done code=0 in_phase=hid'\n")
    t.pen = PianoPenState(connected: true, battery: 83)
    s.press("settings.pen.pair"); says("已连接，电量 83%")
    check(!has("settings.pen.pair") && !has("settings.pen.cancel"), "a connected pen needs no button")
    t.pen = PianoPenState(); page.pen.refresh()
    says("已配对，没有连接")
    check(has("settings.pen.pair"), "it can be paired again")
    for zh in [true, false] {   // the longest text beside the button on the smallest window
      PianoL10n.overrideIsChinese = zh
      let small = Stage(PianoSettingsView(model: page, store: t.store) {}, CGSize(width: 784, height: 488))
      check(small.node("settings.pen.pair").size.width >= 72, "the button keeps its width")
    }
    PianoL10n.overrideIsChinese = true
    t.pen = PianoPenState(numbersMissing: true); page.pen.refresh()
    says("缺少这块屏幕的参数")
    check(!text().contains("侧键"), "a side button does not help a tablet without its panel's numbers")
    for zh in [true, false] {
      PianoL10n.overrideIsChinese = zh
      let small = Stage(PianoSettingsView(model: page, store: t.store) {}, CGSize(width: 784, height: 488))
      check(small.node("settings.pen.pair").size.width >= 72, "the button keeps its width")
    }
    PianoL10n.overrideIsChinese = true
    t.pen = PianoPenState(connected: true, battery: 83, numbersMissing: true); page.pen.refresh()
    says("笔还不能书写")
    t.pen = PianoPenState(connected: true, battery: 83); page.pen.refresh()
    says("已连接，电量 83%")
    print("PASS stylus: not paired, the steps, cancel, a failure, a crash, no program, connected with its battery, paired but away, no numbers of the panel")
  }

  @MainActor static func lockPage() {
    let t = Tablet(), page = t.page
    let s = Stage(PianoSettingsView(model: page, store: t.store) {}, PianoSettingsView.size)
    func now(_ answer: [String: Any]) { Tablet.lockAnswer = answer; page.open(.lock); s.settle(0.4) }
    func text() -> String { s.nodes().map { "\($0.label) \($0.element.accessibilityValue() as? String ?? "")" }.joined(separator: "\n") }
    now([:])
    check(s.nodes().contains { $0.id == "touchlock.retry" }, "no service: try again")
    now(["authdbEnabled": false, "pinEnabled": false, "patternEnabled": false, "faceEnrolled": false])
    fingers(s, "lock, not set", atLeast: 9 + 5)
    let first = text()
    check(first.contains("还没有打开") && first.contains("一笔划过"), first)
    let consequence = first.range(of: "打开触控锁屏会关闭自动登录"), button = first.range(of: "设置…")
    check(consequence != nil && button != nil && consequence!.lowerBound < button!.lowerBound, "the end of the automatic login is said before the first button")
    check(!s.node("face.record").enabled && !s.nodes().contains { $0.id == "touchlock.on" }, "nothing to switch on yet, and no face without a PIN")
    now(["authdbEnabled": true, "pinEnabled": true, "patternEnabled": false, "faceEnrolled": true, "faceReady": true])
    let on = text()
    check(on.contains("已打开：PIN、面容") && !on.contains("打开触控锁屏会关闭自动登录"), on)
    check(s.node("touchlock.off").on && s.node("face.record").enabled && s.nodes().contains { $0.id == "face.delete" }, "one switch for the whole")
    check(!s.nodes().contains { $0.id == "touchlock.first.pin" }, "one method: nothing to choose first")
    check(s.node("touchlock.screen.tablet").on, "tablet lock screen")
    s.press("touchlock.screen.macos")
    check(t.native && s.node("touchlock.screen.macos").on && !s.node("touchlock.screen.tablet").on, "macOS lock screen")
    now(["authdbEnabled": false, "pinEnabled": true, "patternEnabled": true, "faceEnrolled": true])
    check(!s.node("touchlock.on").on && s.nodes().contains { $0.id == "touchlock.first.pattern" }, "switched off, still stored")
    s.press("touchlock.setPin")
    fingers(s, "a new PIN", atLeast: 9 + 12)
    s.press("touchlock.key1")
    check(page.lock.digits == 1 && !s.node("touchlock.next").enabled, "a digit")
    s.press("settings.tab.boot"); s.press("settings.tab.lock")
    check(page.lock.step == .home && page.lock.digits == 0, "another page forgets what was typed")
    s.press("face.record")
    check(page.face.step == .password, "the face's page"); fingers(s, "face password", atLeast: 9 + 2)
    s.press("face.cancel"); check(page.face.step == .home && s.nodes().contains { $0.id == "touchlock.setPin" }, "back")
    let chinese = PianoL10n.overrideIsChinese
    for zh in [true, false] {
      PianoL10n.overrideIsChinese = zh
      let small = Stage(PianoSettingsView(model: page, store: t.store) {}, CGSize(width: 784, height: 488))
      for (method, ids) in [(PianoTouchLockModel.Method.pin, ["touchlock.key1", "touchlock.key0", "touchlock.next", "touchlock.cancel"]), (.pattern, ["touchlock.grid", "touchlock.cancel"])] {
        page.lock.start(method); small.settle()
        for id in ids {
          let frame = small.node(id).element.accessibilityFrame(), room = small.window.frame
          check(room.contains(frame), "\(id) at \(frame) is outside \(room)")
        }
      }
      page.leaveLock()
    }
    PianoL10n.overrideIsChinese = chinese
    print("PASS touch lock: not set, on, switched off, no service, which lock screen, PIN, face")
  }

  /// The fast clock runs only for the panel and for the page of readings.
  @MainActor static func clock() {
    let t = Tablet(), services = t.services, page = services.settings.model
    t.monitor.setClosedInterval(5)
    check(t.monitor.samplingInterval == 5 && !services.watching, "closed")
    services.setPanelOpen(true); check(t.monitor.samplingInterval == 1 && services.watching && t.host.calls.isEmpty, "panel open")
    services.setPanelOpen(false); check(t.monitor.samplingInterval == 5 && !services.watching, "closed again")
    page.section = .touch; page.seen = true; check(t.monitor.samplingInterval == 5, "a page without readings")
    page.section = .energy; check(t.monitor.samplingInterval == 1, "the readings")
    page.seen = false; check(t.monitor.samplingInterval == 5, "covered or closed")
    page.section = .boot; page.seen = true; check(t.host.calls == ["boot?"], "the systems are read when their page shows: \(t.host.calls)")
    for (area, size) in [(NSRect(x: 0, y: 60, width: 1600, height: 978), CGSize(width: 940, height: 640)), (NSRect(x: 0, y: 0, width: 1068, height: 1570), CGSize(width: 940, height: 640)),
                         (NSRect(x: 0, y: 0, width: 800, height: 504), CGSize(width: 784, height: 488))] {
      let f = PianoSettingsWindow.frame(in: area)
      check(f.size == size && area.contains(f), "\(f) in \(area)")
    }
    let window = services.settings.make()
    check(window.accessibilityIdentifier() == "settings.window" && !window.isVisible, "the window's name")
    print("PASS clock: 1 s for the panel and the readings only; the window fits every display")
  }

  @MainActor static func readings() {
    let t = Tablet()
    func now(_ change: (Tablet) -> Void) -> PianoReading { change(t); t.read(); return t.store.reading }
    var r = now { _ in }
    check(r.supply == .resting && r.supplyText == "充电器直接供电，电池不充" && r.heat == .normal && r.heatSentence == nil, r.supplyText)
    r = now { $0.power.charging = true; $0.power.percent = 62; $0.power.timeToFullMin = 75 }
    check(r.supply == .charging && r.supplyText == "正在充电，约 1 小时 15 分钟充满", r.supplyText)
    r = now { $0.power.charging = false; $0.power.online = false; $0.power.timeToEmptyMin = 245 }
    check(r.supply == .battery && r.supplyText == "正在用电池，约剩 4 小时 5 分钟", r.supplyText)
    r = now { $0.sample.skinMC = 44100 }
    check(r.heat == .warm && r.heatSentence!.contains("如果再热一些"), "warm")
    r = now { $0.sample.clusters[1].limitMhz = 2400 }
    check(r.heat == .slowed && r.heatSentence!.contains("已自动降低速度"), "slowed")
    r = now { $0.sample.skinMC = nil }
    check(r.skinC == nil && r.heatText == "读不到温度", "no reading")
    // A text for a report names neither the tablet nor its owner
    let ip4 = [192, 168, 1, 42].map(String.init).joined(separator: "."), ip6 = "fe80" + "::1a2b:3c4d:5e6f:7890", home = "/" + ["Users", "testperson"].joined(separator: "/")
    let red = PianoDiagnostics.redact("Serial: ABCDEF123456\nUUID=12345678-1234-5678-9ABC-DEF012345678\nIP=\(ip4) IPv6=\(ip6)\nMAC=aa:bb:cc:dd:ee:ff\nSSID: MyHomeNet\nPath=\(home)/file\n")
    for secret in ["ABCDEF123456", "12345678-1234", ip4, ip6, "aa:bb:cc", "MyHomeNet", "testperson"] { check(!red.contains(secret), "\(secret) in \(red)") }
    print("PASS header: charging, resting, on battery, warm, slowed, unknown; redaction")
  }
}

// MARK: - Pictures

struct Display { var name = "", size = CGSize(width: 1600, height: 1068), dark = false, solid = false }

@MainActor
struct Pictures {
  let folder: URL
  let wallpaper: NSImage?

  /// The tablet's screen, drawn: a wallpaper and a menu bar. The panel's glass is macOS's; here a blurred wallpaper stands for it.
  func screen(_ d: Display, _ content: some View) -> some View {
    ZStack(alignment: .topLeading) {
      wall(d)
      HStack(spacing: 16) {
        Image(systemName: "apple.logo"); Spacer()
        HStack(spacing: 7) { Image(systemName: "bolt.fill"); Text("97%"); Text("35°C") }.padding(.horizontal, 12).frame(height: 24).background(.white.opacity(0.28), in: Capsule())
        Image(systemName: "wifi"); Image(systemName: "switch.2"); Text("13:24")
      }
      .font(.system(size: 13.5, weight: .medium)).foregroundStyle(.white).padding(.horizontal, 20).frame(width: d.size.width, height: 30).background(.black.opacity(0.25))
      content
    }
    .frame(width: d.size.width, height: d.size.height)
  }
  @ViewBuilder func wall(_ d: Display) -> some View {
    if let wallpaper { Image(nsImage: wallpaper).resizable().aspectRatio(contentMode: .fill).frame(width: d.size.width, height: d.size.height).clipped() }
    else { LinearGradient(colors: [.indigo, .teal, .orange], startPoint: .topLeading, endPoint: .bottomTrailing).frame(width: d.size.width, height: d.size.height) }
  }

  func panel(_ t: Tablet, _ name: String, _ d: Display = Display()) {
    t.read()
    t.store.panelRoom = d.size.height - 30 - 28
    let probe = NSHostingView(rootView: PianoPanelView(store: t.store)).fittingSize
    let height = min(probe.height, t.store.panelRoom), x = d.size.width - 40 - probe.width, y: CGFloat = 46
    let shape = RoundedRectangle(cornerRadius: 26, style: .continuous)
    let ground = d.dark ? Color(white: 0.13) : Color(white: 0.96)
    let view = screen(d, PianoPanelView(store: t.store).frame(width: probe.width, height: height)
      .background {
        if d.solid { ground } else {
          wall(d).blur(radius: 40, opaque: true).offset(x: -x, y: -y).frame(width: probe.width, height: height, alignment: .topLeading).clipped().overlay(ground.opacity(0.62))
        }
      }
      .clipShape(shape).overlay(shape.strokeBorder(.white.opacity(d.dark ? 0.2 : 0.7), lineWidth: 1)).shadow(color: .black.opacity(0.28), radius: 24, y: 10).offset(x: x, y: y))
    Stage(view, d.size, dark: d.dark).picture(folder.appendingPathComponent("\(name).png"))
    print("  \(name)")
  }

  func window(_ t: Tablet, _ name: String, _ d: Display = Display()) {
    t.read()
    let area = NSRect(x: 0, y: 0, width: d.size.width, height: d.size.height - 30)
    let f = PianoSettingsWindow.frame(in: area), shape = RoundedRectangle(cornerRadius: 20, style: .continuous)
    let page = Stage(PianoSettingsView(model: t.page, store: t.store) {}, f.size, dark: d.dark)
    let image = NSImage(size: f.size)
    image.addRepresentation(page.drawn())
    let view = screen(d, Image(nsImage: image)
      .overlay(alignment: .topLeading) {
        HStack(spacing: 9) { ForEach([Color.red, .yellow, .green], id: \.self) { Circle().fill($0).frame(width: 14, height: 14) } }.padding(20)
      }
      .clipShape(shape).overlay(shape.strokeBorder(.primary.opacity(0.15), lineWidth: 0.5)).shadow(color: .black.opacity(0.35), radius: 30, y: 14)
      .offset(x: f.minX, y: 30 + area.maxY - f.maxY))
    Stage(view, d.size, dark: d.dark).picture(folder.appendingPathComponent("\(name).png"))
    print("  \(name)")
  }

  func section(_ t: Tablet, _ s: PianoSettingsSection, lock: [String: Any]? = nil) {
    if let lock { Tablet.lockAnswer = lock }
    t.page.section = s
    if s == .lock { t.page.open(.lock); RunLoop.current.run(until: Date(timeIntervalSinceNow: 0.3)) }
  }

  func all(_ l: String) {
    let none: [String: Any] = ["authdbEnabled": false, "pinEnabled": false, "patternEnabled": false, "faceEnrolled": false]
    let set: [String: Any] = ["authdbEnabled": true, "pinEnabled": true, "patternEnabled": false, "faceEnrolled": true, "faceReady": true]
    let dark = Display(dark: true), solid = Display(solid: true), upright = Display(size: CGSize(width: 1068, height: 1600))
    let scaled = Display(size: CGSize(width: 1280, height: 854)), large = Display(size: CGSize(width: 800, height: 534))
    do {
      var t = Tablet()
      panel(t, "panel-\(l)")
      panel(t, "panel-dark-\(l)", dark)
      t.store.panelPage = .keyboard; panel(t, "panel-keyboard-\(l)")
      t.store.panelPage = .rate; panel(t, "panel-rate-\(l)")
      t.store.panelPage = .tiles
      t.power.charging = true; t.power.percent = 62; t.power.timeToFullMin = 75
      t.store.selectTouchMode(.trackpad); t.store.toggleKeepAwake(); t.store.toggleTorch(); t.store.showUpdateAnswer(.available("1.3.5"))
      panel(t, "panel-on-charging-\(l)")
      t.refuses = 144; t.store.selectRefreshPreset(.max144); RunLoop.current.run(until: Date(timeIntervalSinceNow: 0.2))
      t.power.charging = false; t.power.online = false; t.power.percent = 41; t.power.timeToEmptyMin = 245
      t.sample.skinMC = 45400; t.sample.clusters[1].limitMhz = 2400
      panel(t, "panel-hot-battery-refused-\(l)")
      panel(t, "panel-hot-dark-\(l)", dark)

      t = Tablet()
      t.largest = true; t.store.refreshLocalControls()
      panel(t, "panel-size-\(l)")
      section(t, .display); window(t, "settings-display-size-\(l)")

      t = Tablet()
      for i in 0..<60 {   // five minutes of history
        t.sample.clusters[0].nowMhz = 1100 + 700 * abs(sin(Double(i) / 7)); t.sample.clusters[1].nowMhz = 1500 + 1900 * abs(sin(Double(i) / 9))
        t.sample.gpu.mhz = 220 + 400 * abs(sin(Double(i) / 11)); t.sample.battery.loadMw = 4200 + 2600 * abs(sin(Double(i) / 8))
        t.monitor.setPopoverOpen(i % 2 == 0)
        RunLoop.current.run(until: Date(timeIntervalSinceNow: 0.002))
      }
      t.store.showUpdateAnswer(.upToDate("1.3.4"))
      section(t, .lock, lock: none); window(t, "lock-not-set-\(l)")
      section(t, .lock, lock: set); window(t, "lock-on-\(l)")
      section(t, .lock); t.page.lock.start(.pin); for d in "123".utf8 { t.page.lock.type(d) }
      window(t, "lock-pin-\(l)")
      t.page.lock.start(.pattern); window(t, "lock-pattern-\(l)")
      t.page.leaveLock(); t.page.face.start(); window(t, "lock-face-password-\(l)")
      t.page.leaveLock()
      for s in PianoSettingsSection.allCases where s != .lock { section(t, s); window(t, "\(s.rawValue)-\(l)") }
      (t.host.controls[2] as! Control).on = .needsAuthorization; section(t, .touch); t.page.hostChanged(); window(t, "touch-scroll-not-allowed-\(l)")
      t.host.newVersionHeadline = "拖动窗口跑满 120 Hz · 刷新率可切换到 144 Hz · 新的 Piano Monitor 界面 · PIN 一笔划过解锁"
      t.store.showUpdateAnswer(.available("1.3.5")); section(t, .help); window(t, "help-new-version-\(l)"); window(t, "help-new-version-dark-\(l)", dark)
      window(t, "help-new-version-800x534-\(l)", large)
      t.host.bootState!.pending = "HyperOS"; section(t, .boot); t.page.hostChanged(); window(t, "boot-pending-\(l)")
      t.store.powerSettingsAvailable = false; t.store.chargeLimitAvailable = false; section(t, .cover); window(t, "cover-no-service-\(l)")
    }
    do {   // the other looks and displays
      let t = Tablet()
      panel(t, "panel-reduce-transparency-\(l)", solid)
      panel(t, "panel-1068x1600-\(l)", upright)
      panel(t, "panel-1280x854-\(l)", scaled)
      panel(t, "panel-800x534-\(l)", large)
      section(t, .lock, lock: set)
      window(t, "lock-on-dark-\(l)", dark)
      window(t, "lock-1068x1600-\(l)", upright)
      window(t, "lock-1280x854-\(l)", scaled)
      window(t, "lock-800x534-\(l)", large)
      t.page.lock.start(.pin); window(t, "lock-pin-800x534-\(l)", large); t.page.leaveLock()
      section(t, .cover); window(t, "cover-dark-\(l)", dark)
      section(t, .energy); window(t, "energy-dark-\(l)", dark)
    }
  }
}
