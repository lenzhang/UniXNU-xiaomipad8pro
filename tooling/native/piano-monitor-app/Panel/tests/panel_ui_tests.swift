// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The panel and the settings window as they are drawn, in windows that never come to the screen: every control has its name, is big
// enough for a finger, and does what it says. panel_ui_tests [zh|en DIR [WALLPAPER]]: writes pictures of
// every page and state in that language to DIR instead.
import AppKit
import CoreImage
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
    info.projectURL = URL(string: "https://example.com/project")
    info.noticesURL = URL(string: "https://example.com/notices")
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
  var osk = PianoOskLayoutMode.docked, oskByHand = false, rotate = true, hz = 120.0, refuses: Int?, wanted = 120, penInUse = false, largest = false, saver = false
  var settings = PowerSettingsSnapshot(ok: true, kernelOk: true, dynamicIsland: false)
  var menuProblem: String?   // piano-update's answer when it cannot write the start menu
  var sample = Sample(), power = ErhaiPowerSample(), thermal = ProcessInfo.ThermalState.nominal
  var lock: [String: Any] = ["authdbEnabled": false, "pinEnabled": false, "patternEnabled": false]
  var native = false
  var pen = PianoPenState(), penActions = [kPenActionNone, kPenActionNone]
  var said: [PianoHUDContent] = []   // what the capsule at the bottom of the screen says
  var groupAsked = 0   // questions of the services' own window about the users' group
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
    services = PianoServices(monitor: monitor, store: store, community: PianoCommunityModel(defaults: UserDefaults(suiteName: "w535-panel-none")!, fetch: {
      await MainActor.run { me.groupAsked += 1 }
      return nil
    }))
    page = PianoSettingsModel(store: store, monitor: monitor, lock: PianoTouchLockModel(send: { _ in
      PianoTouchLockStatus(Tablet.lockAnswer).map { .status($0) } ?? .noService
    }, native: ({ MainActor.assumeIsolated { me.native } }, { on in MainActor.assumeIsolated { me.native = on }; return true }), defaults: UserDefaults(suiteName: "w445-panel-ui")!),
                              face: PianoFaceModel(read: { PianoFaceStatus(Tablet.lockAnswer) }), pen: PianoPenModel(defaults: UserDefaults(suiteName: "w481-panel-pen")!),
                              community: PianoCommunityModel(defaults: UserDefaults(suiteName: "w535-panel-none")!, fetch: { nil }))
    UserDefaults(suiteName: "w481-panel-pen")!.removePersistentDomain(forName: "w481-panel-pen")
    me = self
    page.host = host
    page.pen.read = { [unowned self] in pen }
    page.pen.readAction = { [unowned self] in penActions[Int($0.rawValue)] }
    page.pen.writeAction = { [unowned self] in penActions[Int($0.rawValue)] = $1 }
    page.pen.tool = URL(fileURLWithPath: "/nonexistent/piano-pen-pair")
    services.host = host
    page.readPack = { $0 == .metal ? PianoPackInfo(installed: true, detail: "v1.3.4 · ABI 6") : PianoPackInfo(detail: PianoL10n.s(en: "Not installed", zh: "未安装")) }
    store.say = { [unowned self] in said.append($0) }
    store.readTouchMode = { [unowned self] in touch }
    store.writeTouchMode = { [unowned self] in if touchAnswers { touch = $0 } }
    store.readOskMode = { [unowned self] in osk }
    store.writeOskMode = { [unowned self] in osk = $0 }
    store.readOskByHand = { [unowned self] in oskByHand }
    store.writeOskByHand = { [unowned self] in oskByHand = $0 }
    store.lowerOsk = {}
    store.readAutoRotate = { [unowned self] in rotate }
    store.writeAutoRotate = { [unowned self] in rotate = $0 }
    store.readRate = { [unowned self] _ in hz }
    store.readLowered = { [unowned self] hz in
      PianoProMotionCore.lowered(measuredHz: hz, chosenHz: 144, rows: largest ? 2403 : 2136, mostRows: 2307, penInUse: penInUse, saver: saver)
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

  /// The owner's tablet on 2027-01-02 at 19:59 (machdep.piano_power_charge), with what a case changes in it.
  static let charge = """
    input-power: now=31882 mW avg10s=33215 mW (16 readings) battery=16384 mW avg10s=18428 mW (11 readings)
    battery-temp: warm=36.5 cool=36.4 pack0=36.5 pack1=36.4 board=41.9 firmware=41.0 guard=packs
    pump state=cc gate=running adapter=PD PPS auth=yes rung=pump ask=9340mV/3950mA bus=8366mV/2317mA buck=1494mA want=7900mA/2456mA load=0mA \
    by=source chgr=3 batt=4021mA cell=4073-4077mV tbat=365 tconn=340 tskin=346 tdie=475 sessions=4 carried=4 errors=0 last=none \
    exits=connector:1,source-lost:2 turn=connector@1104ms
    source-lists: now=3600-10000/3950,3600-11000/3900,5000/3000,9000/3000 before=3600-10000/4950,3600-11000/4850,5000/3000,9000/3000 lists=4 \
    age_ms=0 this_attach=1 best=3600-10000/4950,3600-11000/4850,5000/3000,9000/3000
    """
  func charge(_ changes: [(String, String)] = []) {
    var text = Self.charge
    for (a, b) in changes { check(text.contains(a), a); text = text.replacingOccurrences(of: a, with: b) }
    (power.charging, power.online, power.percent, power.timeToFullMin) = (true, true, 50, 0)
    sample.charge = MonitorParse.chargeState(text)
    sample.battery = BatteryState(netMw: 16384, inputMw: 31882, external: true, loadMw: 15498).averaged(sample.charge)   // as MonitorRead.sample does
    read()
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
    let host = PianoFirstTouchHostingView(rootView: content)   // no window here is the key window, and a pointer draws in some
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

  /// The control or picture of this name can be seen without scrolling; above it is the page's title.
  func inSight(_ name: String, top: CGFloat = 64, bottom: CGFloat = 0) -> Bool {
    let room = CGRect(x: window.frame.minX, y: window.frame.minY + bottom, width: window.frame.width, height: window.frame.height - top - bottom)
    return nodes().contains { ($0.id == name || $0.label == name) && $0.size.height > 0 && room.contains($0.element.accessibilityFrame()) }
  }

  /// The page scrolls there in a task of its own, which on a busy machine may take longer than any fixed wait.
  func comesInSight(_ name: String, top: CGFloat = 64, bottom: CGFloat = 0) -> Bool {
    let end = Date(timeIntervalSinceNow: 10)
    while !inSight(name, top: top, bottom: bottom) && Date() < end { settle(0.05) }
    return inSight(name, top: top, bottom: bottom)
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

/// The guide on its own stage, with a piano-unlockd that is played.
@MainActor
final class GuideStage {
  final class Service: @unchecked Sendable {   // the model asks one thing at a time and waits for the answer
    var runs = true, pin = false, pattern = false, on = false, autoLogin = true, publicPassword = false, pluginLoads = true, wants: String?, wait = 0.0
    var asked: [String] = []   // command, secret, password
    func answer(_ r: PianoTouchLockRequest) async -> PianoTouchLockReply {
      guard runs else { return .noService }
      var said: [String: Any] = [:]
      if r.command != "status" {
        func text(_ s: PianoSecret?) -> String { s.map { $0.withCString { String(cString: $0) } } ?? "-" }
        asked.append("\(r.command) \(text(r.secret)) \(text(r.password))")
        if wait > 0 { try? await Task.sleep(for: .seconds(wait)) }
        if let wants, text(r.password) != wants { return .refused(code: "invalid_macos_password", detail: "") }
        if r.command == "setup_pin" { pin = true } else { pattern = true }
        guard pluginLoads else { return .refused(code: "enable_authdb_failed", detail: "does not load") }
        (on, autoLogin) = (true, false)
        said["publicPassword"] = publicPassword
      }
      said.merge(["authdbEnabled": on, "pinEnabled": pin, "patternEnabled": pattern, "defaultMode": pattern ? "pattern" : "pin", "autoLoginEnabled": autoLogin]) { a, _ in a }
      return .status(PianoTouchLockStatus(said)!)
    }
  }
  struct Root: View {
    @ObservedObject var store: PianoControlCenterStore
    let lock: PianoTouchLockModel
    @ObservedObject var nav: PianoOnboardingWindowController.NavBox
    var body: some View { PianoOnboardingRootView(store: store, lock: lock, navigator: $nav.navigator) {} }
  }
  let t = Tablet(), service = Service(), nav = PianoOnboardingWindowController.NavBox(), lock: PianoTouchLockModel, s: Stage
  private(set) var opened: [String] = []

  init(_ size: CGSize = CGSize(width: 760, height: 560), dark: Bool = false) {
    let defaults = UserDefaults(suiteName: "w536-guide")!
    defaults.removePersistentDomain(forName: "w536-guide")
    let service = service
    lock = PianoTouchLockModel(send: { await service.answer($0) }, native: ({ false }, { _ in true }), defaults: defaults, firstStart: true)
    nonisolated(unsafe) weak var me: GuideStage?
    s = Stage(Root(store: t.store, lock: lock, nav: nav).environment(\.openURL, OpenURLAction { url in
      MainActor.assumeIsolated { me?.opened.append(url.absoluteString) }
      return .handled
    }), size, dark: dark)
    me = self
    s.window.orderBack(nil)
  }

  func go(_ step: PianoOnboardingStep) { nav.navigator.jump(to: step); s.settle(0.7) }   // the pages slide
  func text() -> String { s.nodes().map { "\($0.label) \($0.element.accessibilityValue() as? String ?? "")" }.joined(separator: "\n") }
  /// One stroke over the board, as the pointer a finger makes.
  func draw(_ dots: Int..., lift: Bool = true) {
    let board = s.window.convertFromScreen(s.node("touchlock.grid").element.accessibilityFrame()), cell = board.width / 3
    func send(_ type: NSEvent.EventType, _ dot: Int) {
      let at = CGPoint(x: board.minX + cell * (CGFloat(dot % 3) + 0.5), y: board.maxY - cell * (CGFloat(dot / 3) + 0.5))
      s.window.sendEvent(NSEvent.mouseEvent(with: type, location: at, modifierFlags: [], timestamp: ProcessInfo.processInfo.systemUptime,
                                            windowNumber: s.window.windowNumber, context: nil, eventNumber: 0, clickCount: 1, pressure: 1)!)
      s.settle(0.02)
    }
    send(.leftMouseDown, dots[0]); dots.dropFirst().forEach { send(.leftMouseDragged, $0) }
    down = { send(.leftMouseUp, dots.last!) }
    if lift { self.lift() }
    s.settle(0.15)
  }
  private var down: (() -> Void)?
  /// A finger left on the board would keep every later stroke of this process from its view.
  func lift() { down?(); down = nil }
}

/// The window server draws glass; a picture made without it loses everything below the glass. The build script
/// renames that one call in the keys of the lock screen (piano-unlock/Plugin), so that they are flat here.
extension PianoSettingsSection {
  static let around = allCases.count + 2   // the controls around every page: the list, the sign and the close button
}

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
    if arguments.last == "guide" { return guide() }   // this one alone
    panel()
    pages()
    community()
    pen()
    lockPage()
    guide()
    clock()
    readings()
    charging()
  }

  /// W-646: the glass became a trackpad and nothing said so. One capsule for each change, whoever made it, and it is in nobody's way.
  @MainActor static func hint() {
    let t = Tablet(), store = t.store
    defer { PianoL10n.overrideIsChinese = true }
    let words = [true: ["触控板模式|手指移动指针，四指连点两下退出", "触屏模式|手指直接点按"],
                 false: ["Trackpad Mode|A finger moves the pointer. Double-tap with four fingers to leave", "Touch Screen Mode|A finger taps what it touches"]]
    for chinese in [true, false] {
      PianoL10n.overrideIsChinese = chinese
      t.said = []
      func heard() -> [String] { t.said.map { $0.title + "|" + $0.subtitle } }
      store.readTouchModeAgain()
      check(heard().isEmpty, "no change, no hint: \(heard())")
      store.selectTouchMode(.trackpad)   // the tile: the driver's own word on it comes as well
      store.readTouchModeAgain()
      check(heard() == [words[chinese]![0]], "the tile: \(heard())")
      t.touch = .direct                  // the four-finger double tap: the driver's word alone
      store.readTouchModeAgain()
      store.readTouchModeAgain()
      check(heard() == words[chinese]! && store.touchMode == .direct, "the double tap: \(heard())")
      t.touchAnswers = false
      store.selectTouchMode(.trackpad)
      check(heard().count == 2, "a wish that is not answered is no change")
      t.touchAnswers = true
      for mode in PianoTouchMode.allCases {
        let bar = PianoGlassHUDController().prepare(PianoHUDContent(icon: mode.symbolName, title: mode.hint.title, subtitle: mode.hint.subtitle))!
        let needs = NSAttributedString(string: mode.hint.subtitle, attributes: [.font: NSFont.systemFont(ofSize: 11, weight: .medium)]).size().width
        check(bar.frame.width >= max(324, needs + 100) && bar.frame.width < 600 && bar.frame.height == 78, "as wide as its words: \(bar.frame.size) for \(needs)")
        check(bar.ignoresMouseEvents && !bar.canBecomeKey && !bar.canBecomeMain && bar.styleMask.contains(.nonactivatingPanel) && !bar.isVisible, "touches go through, no focus")
        check(bar.level.rawValue > Int(CGWindowLevelForKey(.assistiveTechHighWindow)) && bar.collectionBehavior.isSuperset(of: [.canJoinAllSpaces, .fullScreenAuxiliary]),
              "above the on-screen keyboard and full-screen apps")
      }
    }
    // A Monitor that starts in trackpad mode takes it as it is.
    let later = PianoControlCenterStore(registerNotifications: false)
    var said = 0
    later.say = { _ in said += 1 }
    later.readTouchMode = { .trackpad }
    let services = PianoServices(monitor: t.monitor, store: later)
    later.readTouchModeAgain()
    check(later.touchMode == .trackpad && said == 0, "the mode at the start is no change")
    withExtendedLifetime(services) {}
  }

  @MainActor static func panel() {
    let t = Tablet(), store = t.store
    var opened: [PianoSettingsSection?] = [], groups: [String?] = []
    store.onOpenSettings = { opened.append($0); groups.append($1) }
    let s = Stage(PianoPanelView(store: store), nil)
    check(s.view.bounds.size == PianoPanelView.size, "the panel is \(s.view.bounds.size)")
    fingers(s, "panel", atLeast: 8)

    // Trackpad mode: off is grey; on says how to come back, and only until the panel opens again
    check(!s.node("tile.touchMode").on && s.node("tile.touchMode").label.contains("手指直接点"), s.node("tile.touchMode").label)
    s.press("tile.touchMode")
    check(t.touch == .trackpad && s.node("tile.touchMode").on && s.node("tile.touchMode").label.contains("四指连点两下屏幕可以切换回来"), s.node("tile.touchMode").label)
    store.panelOpens()
    s.settle()
    check(s.node("tile.touchMode").label.contains("手指移动指针"), "after the next opening: " + s.node("tile.touchMode").label)
    s.press("tile.touchMode")
    t.touchAnswers = false
    s.press("tile.touchMode")
    s.settle(0.25)
    check(!s.node("tile.touchMode").on && s.node("tile.touchMode").label.contains("触屏没有回应"), "refused: " + s.node("tile.touchMode").label)
    t.touchAnswers = true
    hint()

    // Keyboard and refresh rate: a page of rows, chosen and back; the header stays
    s.press("tile.keyboard")
    check(s.nodes().contains { $0.id == "panel.status" } && !s.nodes().contains { $0.id == "tile.torch" } && s.node("osk.0").on, "the keyboard's page")
    fingers(s, "keyboard page", atLeast: 7)
    check(s.node("osk.when.auto").on && !s.node("osk.when.byHand").on, "automatic is the default")
    s.press("osk.when.byHand")
    check(t.oskByHand && t.osk == .docked && s.node("osk.when.byHand").on && !s.node("osk.when.auto").on, "by the icon alone, and the page stays")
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
    // Low Power Mode has it at 60: the tile says so and 144 stays chosen
    (t.hz, t.saver) = (60, true)
    store.refreshLocalControls()
    s.settle()
    check(s.node("tile.rate").label.contains("低电量模式下为 60 Hz") && store.refreshPreset == .max144, "Low Power Mode: " + s.node("tile.rate").label)
    (t.hz, t.saver) = (144, false)
    store.refreshLocalControls()
    s.settle()
    check(s.node("tile.rate").label.contains("144 Hz") && store.rateLowered == nil, "Low Power Mode is off: " + s.node("tile.rate").label)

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
    check(opened == [.display, .energy, nil] && groups == ["torch", nil, nil] && t.host.calls == ["close", "close", "close"], "\(opened) \(t.host.calls)")
    store.showUpdateAnswer(.available("1.3.5"))
    s.settle()
    check(s.node("panel.settings").label.contains("有新版本 v1.3.5"), s.node("panel.settings").label)
    s.press("panel.settings")
    check(opened.last == .update, "a new version leads to the updates")
    var reports = 0
    store.onOpenFeedback = { reports += 1 }
    s.press("panel.feedback")
    check(reports == 1 && t.host.calls.count == 5 && t.host.calls.last == "close", "the way to report a problem: \(reports) \(t.host.calls)")
    print("PASS panel: names, sizes, read-back, refusals, sub-pages, what closes it")
  }

  @MainActor static func pages() {
    let t = Tablet(), page = t.page, host = t.host
    var closed = 0
    let s = Stage(PianoSettingsView(model: page, store: t.store) { closed += 1 }, PianoSettingsView.size)
    check(page.section == .display && PianoSettingsSection.allCases.first == .display, "the first page is the first of the list")
    // How many controls each page has of its own.
    let own: [PianoSettingsSection: Int] = [.touch: 8, .display: 12, .energy: 3, .cover: 4, .boot: 4, .update: 5, .help: 5, .bar: 21]
    for section in PianoSettingsSection.allCases where section != .lock {
      s.press("settings.tab.\(section.rawValue)")
      check(page.section == section && s.node("settings.tab.\(section.rawValue)").on, "\(section)")
      fingers(s, "\(section)", atLeast: PianoSettingsSection.around + own[section]!)
    }
    s.press("settings.close")
    check(closed == 1, "close")
    // The sign: the maker's name and the version; it leads to the codes, which all can be seen at once.
    page.section = .touch; s.settle()
    check(["爸爸的魔法工坊", "lenzhang · v1.3.4"].allSatisfy(s.node("settings.author").label.contains), s.node("settings.author").label)
    PianoL10n.overrideIsChinese = false
    let english = Stage(PianoSettingsView(model: page, store: t.store) {}, PianoSettingsView.size)
    check(["lenzhang", "爸爸的魔法工坊 · v1.3.4"].allSatisfy(english.node("settings.author").label.contains), english.node("settings.author").label)
    PianoL10n.overrideIsChinese = true
    for size in [PianoSettingsView.size, CGSize(width: 784, height: 488)] {
      page.section = .touch
      let stage = Stage(PianoSettingsView(model: page, store: t.store) {}, size)
      stage.press("settings.author"); stage.settle(0.3)
      check(page.section == .help && stage.comesInSight("settings.tab.help", top: 48, bottom: 68), "the sign opens the page, and the list shows it: \(size)")
      for code in ["二维码：在小红书关注", "二维码：加入 QQ 交流群"] { check(stage.comesInSight(code), "\(code) at \(size)") }
      // The panel's way to the flashlight's levels: the rows are in sight, though they are the page's last.
      page.open(.display, at: "torch"); stage.settle(0.3)
      for id in ["torch.100", "torch.200", "torch.400"] { check(stage.comesInSight(id), "\(id) at \(size)") }
      page.section = .touch; stage.settle(); page.open(.display); stage.settle(0.3)
      check(!stage.inSight("torch.400") && stage.inSight("tile.autoBrightness"), "opened by its name: from the top")
    }

    page.section = .touch; s.settle()
    s.press("settings.touch.trackpad"); check(t.touch == .trackpad && s.node("settings.touch.trackpad").on, "trackpad row")
    s.press("settings.osk.1"); check(t.osk == .split, "keyboard row")
    s.press("settings.osk.when.byHand"); check(t.oskByHand && t.osk == .split && s.node("settings.osk.when.byHand").on, "the keyboard by its icon alone")
    s.press("settings.osk.when.auto"); check(!t.oskByHand && s.node("settings.osk.when.auto").on && !s.node("settings.osk.when.byHand").on, "and by itself again")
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
    s.press("tile.autoBrightness"); check(!t.settings.autoBrightness, "brightness")
    host.calls = []; s.press("panel.lockSettings"); check(host.calls == ["open"], "macOS's own lock screen settings")
    // Why the panel runs at 120: the size before the pen, and nothing once neither holds
    for (largest, pen, says) in [(true, true, "当前显示大小下为 120 Hz"), (false, true, "用触控笔时为 120 Hz"), (false, false, "")] {
      (t.hz, t.largest, t.penInUse) = (120, largest, pen)
      t.store.refreshLocalControls(); s.settle()
      let notes = s.nodes().map { ($0.element.accessibilityValue() as? String) ?? $0.label }.filter { $0.contains("下为 120 Hz") || $0.contains("时为 120 Hz") }
      check(says.isEmpty ? notes.isEmpty && s.node("settings.rate.120").on : notes.count == 1 && notes[0].hasPrefix(says) && s.node("settings.rate.144").on, "why 120: \(notes)")
    }
    // The Dynamic Island: kept for the next start; the row waits while the start menu is written, and says what comes or why not.
    func says(_ text: String) -> Bool { s.nodes().contains { (($0.element.accessibilityValue() as? String) ?? $0.label).contains(text) } }
    t.store.islandShown = false; s.settle()
    check(!s.node("settings.island").on && s.node("settings.island").enabled && says("下次重启后生效") && !says("重启平板后"), "off, as this start has it")
    s.press("settings.island")
    check(t.store.islandBusy && !s.node("settings.island").enabled && t.settings.dynamicIsland == false, "the start menu is being written")
    s.settle(0.5)
    check(t.settings.dynamicIsland == true && s.node("settings.island").on && s.node("settings.island").enabled && says("已打开，重启平板后出现灵动岛"), "on from the next start on")
    s.press("settings.island"); s.settle(0.5)
    check(!s.node("settings.island").on && !says("重启平板后"), "back to what this start has: nothing to restart for")
    for (answer, why) in [("piano-update: an update is being prepared: try again afterwards", "正在准备更新"), ("piano-update: the boot menu could not be written", "启动菜单没能写入")] {
      t.menuProblem = answer
      s.press("settings.island"); s.settle(0.5)
      check(t.settings.dynamicIsland == false && !s.node("settings.island").on && says(why), "not kept: \(why)")
    }
    t.menuProblem = nil
    t.settings.dynamicIsland = true; t.store.islandOn = true; t.store.islandShown = true; s.settle()
    check(s.node("settings.island").on && !says("重启平板后"), "on, after the restart")
    s.press("settings.island"); s.settle(0.5)
    check(t.settings.dynamicIsland == false && !s.node("settings.island").on && says("已关闭，重启平板后灵动岛消失"), "off from the next start on")
    t.store.islandOn = nil; s.settle()
    check(!s.node("settings.island").enabled, "no service, or an older one: greyed out")
    t.store.islandOn = true
    page.section = .bar; s.settle()
    check(says("灵动岛旁边放不下"), "what goes first is said")
    page.section = .display; t.store.islandShown = false; s.settle()
    page.section = .bar; s.settle()
    check(!says("灵动岛旁边放不下"), "without the island nothing of it is said here")
    page.section = .energy; s.settle()
    var copied = ""
    page.copy = { copied = $0 }
    s.press("telemetry.copy")
    check(copied.hasPrefix("Device: Xiaomi Pad 8 Pro") && copied.contains("97%") && copied.contains("v1.3.4"), copied)
    s.press("tile.chargeLimit"); check(t.settings.chargeLimit && s.node("tile.chargeLimit").on, "80%")
    s.press("tile.deepSleep"); check(!t.settings.autoDeepSleep && !s.node("tile.deepSleep").on, "deep sleep")
    page.section = .cover; s.settle()
    s.press("panel.lid.displayOff"); check(!t.settings.lidSleepOnBattery && s.node("panel.lid.displayOff").on, "cover")
    s.press("panel.key.sleep"); check(!t.settings.powerKeyDisplayOff && s.node("panel.key.sleep").on, "power key")
    t.store.powerSettingsAvailable = false; t.store.chargeLimitAvailable = false
    for (section, rows) in [(PianoSettingsSection.cover, ["panel.lid.sleep", "panel.key.sleep"]), (.energy, ["tile.chargeLimit", "tile.deepSleep"]), (.display, ["tile.autoBrightness"])] {
      page.section = section; s.settle()
      check(rows.allSatisfy { !s.node($0).enabled } && says("电源服务没有回应"), "no service: greyed out, and the page says why: \(section)")
    }
    page.section = .boot; s.settle()
    host.calls = []
    for name in ["android", "ubuntu", "macos", "fastboot"] { s.press("panel.boot.\(name)") }
    check(host.calls == ["boot android", "boot ubuntu", "boot macos", "boot fastboot"], "\(host.calls)")
    check(!s.nodes().contains { $0.id == "panel.boot.cancelPending" }, "nothing is pending")
    host.bootState!.pending = "HyperOS"; page.hostChanged(); s.settle()
    s.press("panel.boot.cancelPending"); check(host.calls.last == "cancel", "cancel")
    host.bootTargets = []; page.hostChanged(); s.settle()
    check(!s.nodes().contains { $0.id.hasPrefix("panel.boot.android") }, "no service, no rows")
    page.section = .update; s.settle()
    host.calls = []
    s.press("panel.update"); s.press("menu.showChangelog"); s.press("panel.upgrade")
    check(host.calls == ["check", "changelog", "upgrade"], "\(host.calls)")
    // A new version: its number, its headline, and one button beside the other in place of the row. Also on the smallest window, in both languages.
    host.newVersionHeadline = "窗口更流畅 · 安装更可靠"
    t.store.showUpdateAnswer(.available("1.3.5")); s.settle(); s.press("panel.update"); check(host.calls.last == "upgrade", "a found version is offered")
    fingers(s, "updates with a new version", atLeast: PianoSettingsSection.around + own[.update]!)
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
    s.press("packs.metal"); check(copied == "sudo piano-update install --pack directmetal", copied)
    s.press("packs.inference"); check(copied == "sudo piano-update install --pack directinfer", copied)
    page.section = .help; s.settle()
    var windows: [String] = []
    page.openFeedback = { windows.append("feedback") }; page.openGuide = { windows.append("guide") }
    s.press("panel.report"); s.press("panel.guide"); check(windows == ["feedback", "guide"], "\(windows)")
    s.press("community.copyNumber"); check(copied == "1137270852" && s.node("community.copyNumber").label == "已复制", copied)
    host.calls = []; s.press("about.project"); s.press("about.notices"); check(host.calls == ["open", "open"], "\(host.calls)")
    page.section = .bar; s.settle()
    s.press("cust.bar.memory"); check(host.flag(on: .ErhaiFlagBarMemory) && s.node("cust.bar.memory").on, "a flag")
    s.press("cust.refresh.10"); check(host.refreshSeconds == 10 && s.node("cust.refresh.10").on && !s.node("cust.refresh.5").on, "refresh")
    s.press("cust.place.bar.keep-awake"); check(host.inBar == ["keep-awake"], "own icon")
    s.press("cust.launchAtLogin"); check(!host.launchesAtLogin, "login")
    host.calls = []; s.press("cust.reset"); s.press("menu.quitApp"); check(host.calls == ["reset", "quit"], "\(host.calls)")
    print("PASS window: 8 pages, the sign, every row pressed and read back, sizes")
  }

  /// The users' group: the one built in, the server's, the last one known after a restart; what the drawn code says to a reader.
  @MainActor static func community() {
    let name = NSTemporaryDirectory() + "w535-panel-group-\(getpid())"   // two runs at a time do not share it, and none leaves it behind
    let t = Tablet(), suite = UserDefaults(suiteName: name)!
    defer { suite.removePersistentDomain(forName: name) }
    nonisolated(unsafe) var answer: Data?, asked = 0
    func model() -> PianoCommunityModel { PianoCommunityModel(defaults: suite, fetch: { await MainActor.run { asked += 1; return answer } }) }
    func said(_ group: String) -> Data { Data("{\"group\":{\(group)}}".utf8) }
    func codes(_ m: PianoCommunityModel, dark: Bool, _ size: CGSize = CGSize(width: 940, height: 1200)) -> [CIQRCodeFeature] {
      let page = PianoSettingsModel(store: t.store, monitor: t.monitor, community: m)
      page.host = t.host
      page.section = .help
      let stage = Stage(PianoSettingsView(model: page, store: t.store) {}, size, dark: dark)
      let shown = stage.nodes().map { "\($0.label) \($0.element.accessibilityValue() as? String ?? "")" }.joined(separator: "\n")
      check(shown.contains("群号：" + m.group.number) && shown.contains("用手机 QQ 扫码加入"), shown)
      let reader = CIDetector(ofType: CIDetectorTypeQRCode, context: nil, options: [CIDetectorAccuracy: CIDetectorAccuracyHigh])!
      return reader.features(in: CIImage(bitmapImageRep: stage.drawn())!).compactMap { $0 as? CIQRCodeFeature }
    }
    func settle() { RunLoop.current.run(until: Date(timeIntervalSinceNow: 0.1)) }

    // No answer: the group built in, and its code can be read from the page in both looks (each picture has 2 pixels a point)
    let m = model(), start = ContinuousClock.now
    m.refresh(now: start); settle()
    check(asked == 1 && m.group == .builtIn && suite.data(forKey: PianoCommunityGroup.key) == nil, "no answer: \(m.group)")
    for dark in [false, true] {
      let found = codes(m, dark: dark).filter { $0.messageString == "https://qm.qq.com/q/c2uFEN0QOA" }
      check(found.count == 1 && found[0].bounds.width >= 2 * 120, "dark \(dark): \(found.map(\.bounds))")
    }
    // Opened again: one question in 10 minutes
    answer = said(#""kind":"qq","name":"MacOSonArm 2","number":"987654321","link":"https://qm.qq.com/q/next""#)
    m.refresh(now: start + .seconds(599)); settle()
    check(asked == 1 && m.group == .builtIn, "asked \(asked) times")
    m.refresh(now: start + .seconds(600)); settle()
    check(asked == 2 && m.group.number == "987654321" && codes(m, dark: false).contains { $0.messageString == "https://qm.qq.com/q/next" }, "another group: \(m.group)")
    check(model().group == m.group && PianoCommunityGroup.known(suite) == m.group, "after a restart")
    // Anything else changes nothing
    let qq = #""kind":"qq","name":"x""#, link = #""link":"https://qm.qq.com/q/x""#
    for bad in [Data(), Data("<html>".utf8), Data("{}".utf8), Data("[]".utf8), said(""), said(#"\#(qq),"number":"1""#), said(#"\#(qq),"number":12345,\#(link)"#),
                said(#"\#(qq),"number":"12a45",\#(link)"#), said(#"\#(qq),"number":"",\#(link)"#), said(#"\#(qq),"number":"１２３",\#(link)"#), said(#"\#(qq),"number":"\#(String(repeating: "1", count: 21))",\#(link)"#),
                said(#"\#(qq),"number":"12345","link":"http://qm.qq.com/q/x""#), said(#"\#(qq),"number":"12345","link":"https://""#), said(#"\#(qq),"number":"12345","link":"https://qm.qq.com/\#(String(repeating: "a", count: 200))""#),
                said(#"\#(qq),"number":"12345","link":"mqq://x""#), said(#""kind":"irc","name":"x","number":"12345",\#(link)"#)] {
      answer = bad
      let next = model()
      next.refresh(); settle()
      check(next.group.number == "987654321" && model().group == next.group, "\(String(decoding: bad, as: UTF8.self)) was taken: \(next.group)")
    }
    suite.set(Data("{".utf8), forKey: PianoCommunityGroup.key)
    check(model().group == .builtIn, "what is on disk is damaged")
    suite.removeObject(forKey: PianoCommunityGroup.key)
    // The longest link still gives a code that can be read; the texts fit the smallest window
    let long = "https://qm.qq.com/" + String(repeating: "a", count: 182)
    answer = said(#""kind":"qq","name":"\#(String(repeating: "名", count: 40))","number":"123456789012","link":"\#(long)""#)
    let last = model()
    last.refresh(); settle()
    check(codes(last, dark: true, CGSize(width: 784, height: 1200)).contains { $0.messageString == long }, "a link of \(long.count)")
    let began = ContinuousClock.now
    check(PianoCommunityGroup.builtIn.code() != nil, "the code")
    print("PASS group: built in, replaced, after a restart, 16 bad answers ignored, the code read from the page; drawn in \(ContinuousClock.now - began)")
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
    /// The row says how the pairing ended with the program's last line; its button changes when the program is gone, later on a busy host.
    func over(line: Int = #line) {
      let end = Date(timeIntervalSinceNow: 5)
      while page.pen.pairing && Date() < end { s.settle(0.05) }
      check(!page.pen.pairing, "the program is still there", line: line)
      s.settle()
    }
    func tool(_ body: String) {
      let url = FileManager.default.temporaryDirectory.appendingPathComponent("pen-tool-\(UUID().uuidString)")
      try! ("#!/bin/sh\nsay() { echo \"2026-12-31T20:00:00.000+0800 [1] $1\"; }\n[ \"$1\" = pair ] && read a && [ \"$a\" = y ] || exit 9\nread b && exit 9\n" + body).write(to: url, atomically: true, encoding: .utf8)
      try! FileManager.default.setAttributes([.posixPermissions: 0o755], ofItemAtPath: url.path)
      page.pen.tool = url
    }
    page.pen.refresh()
    says("未配对")
    check(page.pen.verb == "配对", "a pen macOS does not know")
    check(!has("settings.pen.upper.0") && !has("settings.pen.third.0"), "no pen, no buttons of it")
    fingers(s, "touch page", atLeast: PianoSettingsSection.around + 8)
    s.press("settings.pen.pair"); says("没有安装配对程序")
    check(has("settings.pen.pair"), "it can be tried again")

    tool("trap 'say \"end: result=cancelled code=6\"; exit 143' TERM\nsay 'phase: radio limit=20'\nsay 'phase: dock limit=120'\nwhile :; do sleep 0.05; done\n")
    s.press("settings.pen.pair"); says("把笔吸到平板边上")
    check(has("settings.pen.cancel") && !has("settings.pen.pair"), "one button: it cancels now")
    s.press("settings.pen.cancel"); says("未配对"); over()
    check(has("settings.pen.pair") && !page.pen.pairing, "cancelled")
    s.press("settings.pen.pair"); says("把笔吸到平板边上")
    NotificationCenter.default.post(name: NSApplication.willTerminateNotification, object: nil)
    for _ in 0..<100 where page.pen.pairing { s.settle(0.05) }
    check(!page.pen.pairing && text().contains("未配对"), "the app that quits takes its pairing along")

    tool("say 'phase: scan limit=120'\nsay 'end: result=no-pen code=4 in_phase=scan'\nexit 4\n")
    s.press("settings.pen.pair"); says("蓝牙没有收到这支笔"); over()
    tool("say 'phase: scan limit=120'\nkill -9 $$\n")
    s.press("settings.pen.pair"); says("配对程序自己停止了")

    tool("say 'phase: pair limit=40'\nsay 'end: result=done code=0 in_phase=hid'\n")
    t.pen = PianoPenState(connected: true, battery: 83)
    s.press("settings.pen.pair"); says("已连接，电量 83%"); over()
    check(!has("settings.pen.pair") && !has("settings.pen.cancel"), "a connected pen needs no button")
    t.pen = PianoPenState(); page.pen.refresh()
    says("已配对，没有连接"); says("重新配对")
    check(has("settings.pen.pair"), "it can be paired again")
    // Its buttons: as they were until something is chosen, each for itself
    check(s.node("settings.pen.upper.0").on && s.node("settings.pen.third.0").on, "nothing was chosen yet")
    fingers(s, "touch page with a pen", atLeast: PianoSettingsSection.around + 16)
    s.press("settings.pen.upper.1"); s.settle()
    check(t.penActions == [kPenActionUndo, kPenActionNone] && s.node("settings.pen.upper.1").on && !s.node("settings.pen.upper.0").on, "\(t.penActions)")
    s.press("settings.pen.third.3"); s.settle()
    check(t.penActions == [kPenActionUndo, kPenActionKeyboard] && s.node("settings.pen.third.3").on && s.node("settings.pen.upper.1").on, "\(t.penActions)")
    s.press("settings.pen.third.2"); s.press("settings.pen.upper.0"); s.settle()
    check(t.penActions == [kPenActionNone, kPenActionScreenshot] && s.node("settings.pen.upper.0").on, "\(t.penActions)")
    says("打开截图工具"); says("笔的第三个键")
    t.pen = PianoPenState(refused: true); page.pen.refresh()
    says("macOS 已接上笔，但笔的驱动没有接手")
    check(!has("settings.pen.pair") && !text().contains("未配对"), "macOS has this pen: there is nothing to pair")
    t.pen = PianoPenState(); page.pen.refresh()
    says("重新配对")
    tool("say 'phase: scan limit=120'\nsay 'end: result=swapped code=6 in_phase=ask'\nexit 6\n")
    s.press("settings.pen.pair"); says("中途换了另一支笔")
    t.pen = PianoPenState(connected: true); page.pen.refresh()
    t.pen = PianoPenState(); page.pen.refresh()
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
    fingers(s, "lock, not set", atLeast: PianoSettingsSection.around + 5)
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
    fingers(s, "a new PIN", atLeast: PianoSettingsSection.around + 12)
    s.press("touchlock.key1")
    check(page.lock.digits == 1 && !s.node("touchlock.next").enabled, "a digit")
    s.press("settings.tab.boot"); s.press("settings.tab.lock")
    check(page.lock.step == .home && page.lock.digits == 0, "another page forgets what was typed")
    s.press("face.record")
    check(page.face.step == .password, "the face's page"); fingers(s, "face password", atLeast: PianoSettingsSection.around + 2)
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

  /// The welcome guide's second step: the lock screen's pattern or PIN, drawn and typed on the real page (W-536).
  @MainActor static func guide() {
    let pattern = "0-1-2-5"
    var g = GuideStage()
    check(PianoOnboardingStep.defaultSequence.prefix(2) == [.hello, .unlock], "the lock comes right after hello")
    check(!g.s.nodes().contains { $0.id == "touchlock.grid" } && g.service.asked.isEmpty, "hello asks the service nothing")
    g.go(.unlock)
    // The board: too few dots, another line the second time, the same line
    check(g.text().contains("画一个解锁手势") && g.text().contains("不再自动进入桌面") && g.s.nodes().contains { $0.id == "guide.later" } && !g.s.nodes().contains { $0.id == "guide.next" }, g.text())
    g.draw(0, 1, 2); check(g.lock.step == .enter(.pattern) && g.text().contains("至少要连接 4 个点"), g.text())
    g.draw(0, 1, 2, 5); check(g.lock.step == .again(.pattern) && g.text().contains("再画一次确认") && !g.text().contains("至少要连接"), g.text())
    g.draw(0, 3, 6, 7); check(g.lock.step == .enter(.pattern) && g.text().contains("两次输入不一样") && g.service.asked.isEmpty, g.text())
    g.draw(0, 1, 2, 5); g.draw(0, 1, 2, 5); g.s.settle(0.3)
    check(g.service.asked == ["setup_pattern \(pattern) -"], "no password is asked or sent: \(g.service.asked)")
    check(g.text().contains("锁屏设好了") && g.text().contains("自动登录已随之关闭") && !g.s.nodes().contains { $0.id == "guide.changePassword" || $0.id == "guide.later" }, g.text())
    g.s.press("guide.next"); g.s.settle(0.6); check(g.nav.navigator.currentStep == .touch, "on to the touch page")
    g.go(.unlock); check(g.text().contains("锁屏已经设好了") && !g.s.nodes().contains { $0.id == "touchlock.grid" }, "set already: nothing to draw")
    var opened = 0
    g.t.store.onOpenTouchLock = { _ in opened += 1 }
    g.s.press("guide.lockSettings"); check(opened == 1, "to the settings")

    // The public default password is said, with the way to change it
    g = GuideStage(); g.service.publicPassword = true; g.go(.unlock)
    g.draw(0, 1, 2, 5); g.draw(0, 1, 2, 5); g.s.settle(0.3)
    check(g.text().contains("公开的默认密码"), g.text())
    g.s.press("guide.changePassword"); check(g.opened == ["x-apple.systempreferences:com.apple.Users-Groups-Settings.extension"], "\(g.opened)")

    // Later: nothing changes, and what was begun is forgotten
    g = GuideStage(); g.go(.unlock); g.draw(0, 1, 2, 5)
    g.s.press("guide.later"); g.s.settle(0.6)
    check(g.nav.navigator.currentStep == .touch && g.service.asked.isEmpty && g.service.autoLogin && g.lock.step == .home, "skipped")
    g.go(.unlock); check(g.lock.step == .enter(.pattern), "back again: from the start")

    // A PIN instead, and back to the pattern
    g.s.press("guide.usePin"); check(g.text().contains("4 到 8 位数字") && !g.s.node("touchlock.next").enabled, g.text())
    g.s.press("guide.usePattern"); check(g.lock.step == .enter(.pattern), "the board again"); g.s.press("guide.usePin")
    for d in "2580" { g.s.press("touchlock.key\(d)") }
    g.s.press("touchlock.next"); check(g.text().contains("再输入一次确认"), g.text())
    for d in "2580" { g.s.press("touchlock.key\(d)") }
    g.s.settle(0.3); check(g.service.asked == ["setup_pin 2580 -"] && g.text().contains("PIN 已设置"), "\(g.service.asked)")

    // The service wants the password: as in the settings, without a reproach; cancelled, the board comes back
    g = GuideStage(); g.service.wants = "right"; g.go(.unlock)
    g.draw(0, 1, 2, 5); g.draw(0, 1, 2, 5); g.s.settle(0.3)
    check(g.lock.step == .password(.set(.pattern)) && g.lock.problem == nil && g.text().contains("用 Mac 登录密码确认"), g.text())
    g.s.press("touchlock.cancel"); check(g.lock.step == .enter(.pattern), "cancelled")
    g.draw(0, 1, 2, 5); g.draw(0, 1, 2, 5); g.s.settle(0.3)
    _ = g.lock.submit(password: "wrong".utf8); g.s.settle(0.3); check(g.text().contains("密码不对"), g.text())
    _ = g.lock.submit(password: "right".utf8); g.s.settle(0.3)
    check(g.service.asked.suffix(2) == ["setup_pattern \(pattern) wrong", "setup_pattern \(pattern) right"] && g.lock.isOn, "\(g.service.asked)")

    // Left while the service works: the work ends, and its answer counts
    g = GuideStage(); g.service.wait = 0.5; g.go(.unlock)
    g.draw(0, 1, 2, 5); g.draw(0, 1, 2, 5)
    check(g.lock.step == .working && !g.s.node("guide.later").enabled, "at work")
    g.go(.touch); g.s.settle(0.7); check(g.lock.isOn, "done meanwhile")

    // Stored, but the lock screen was not switched over; and no service at all
    g = GuideStage(); g.service.pluginLoads = false; g.go(.unlock)
    g.draw(0, 1, 2, 5); g.draw(0, 1, 2, 5); g.s.settle(0.4)
    check(g.text().contains("锁屏没有切换成功") && g.s.nodes().contains { $0.id == "guide.lockSettings" } && g.service.autoLogin, g.text())
    g = GuideStage(); g.service.runs = false; g.go(.unlock)
    check(g.text().contains("没有运行") && g.s.nodes().contains { $0.id == "guide.later" }, g.text())
    g.service.runs = true; g.s.press("guide.retry"); g.s.settle(0.2); check(g.lock.step == .enter(.pattern), "found again")

    // Every display: all of it is on the page, above the bar, and big enough for a finger
    let chinese = PianoL10n.overrideIsChinese
    for zh in [true, false] {
      PianoL10n.overrideIsChinese = zh
      for screen in [CGSize(width: 1600, height: 1038), CGSize(width: 1068, height: 1570), CGSize(width: 800, height: 504), CGSize(width: 534, height: 770)] {
        let size = PianoOnboardingWindowGeometry.targetFrame(for: CGRect(origin: .zero, size: screen)).size
        let g = GuideStage(size); g.go(.unlock)
        func fits(_ what: String, _ ids: [String]) {
          let bar = g.s.node("guide.later").element.accessibilityFrame(), room = g.s.window.frame
          for id in ids {
            let n = g.s.node(id), f = n.element.accessibilityFrame()
            check(room.contains(f) && f.minY >= bar.maxY && f.maxY <= room.maxY - 30 && f.width >= 44 && f.height >= 44, "\(what) at \(size): \(id) \(f), the bar \(bar), the window \(room)")
          }
        }
        fits("board", ["touchlock.grid", "guide.usePin"])
        g.draw(0, 1, 2); fits("board with a problem", ["touchlock.grid", "guide.usePin"])
        g.s.press("guide.usePin")
        let keys = (0...9).map { "touchlock.key\($0)" } + ["guide.usePattern"]
        fits("keys", keys + ["touchlock.next"])
        for d in "2580" { g.lock.type(d.asciiValue!) }; g.lock.next()
        for d in "2581" { g.lock.type(d.asciiValue!) }; g.s.settle(); check(g.lock.problem != nil, "two PINs"); fits("keys with a problem", keys)
      }
    }
    PianoL10n.overrideIsChinese = chinese
    print("PASS guide: the lock is its second step; board, wrong and right repeat, PIN, later, password, default password, no service, every display")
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
    func asked() -> Int { RunLoop.current.run(until: Date(timeIntervalSinceNow: 0.1)); return t.groupAsked }
    page.seen = false; page.section = .help; services.setPanelOpen(true); services.setPanelOpen(false)
    check(asked() == 0, "the group is not asked for while its page is not seen")
    page.seen = true; check(asked() == 1, "the page opens: one question")
    page.section = .boot; page.section = .help; page.seen = false; page.seen = true; check(asked() == 1, "opened again at once: no other")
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

// MARK: - Where the charger's power goes

extension PanelUITests {
  @MainActor static func charging() {
    let t = Tablet()
    func watts(_ title: String) -> Double? { t.store.reading.power.first { $0.title == title }.flatMap { Double($0.value.dropLast(2)) } }
    func limit(_ changes: [(String, String)], line: Int = #line) -> String? { t.charge(changes); return t.store.reading.limitSentence }
    let lowered = "充电器现在最多给 33 W。这是它自己从 41 W 降下来的，通常是因为发热。"
    let unverified = "这个充电器没有通过小米快充验证，平板不会用它的全部功率。"
    let warm = "温度偏高，充电放慢了。", cold = "电池太凉，充电放慢了。", full = "电池快充满了，充电会慢下来。"

    // The question of that evening: why only 16 W?
    check(limit([]) == lowered, t.store.reading.limitSentence ?? "nothing")
    check(t.store.reading.power.map { "\($0.title) \($0.value)" } == ["充电器输入 33.2 W", "充入电池 18.4 W", "平板用电和损耗 14.8 W"], "\(t.store.reading.power)")
    check(t.store.reading.split == "充电器 33 W = 充入电池 18 W + 平板用电和损耗 15 W", t.store.reading.split ?? "nothing")
    PianoL10n.overrideIsChinese = false
    check(limit([]) == "The charger gives at most 33 W now. It lowered this itself from 41 W, usually because it is hot.", t.store.reading.limitSentence ?? "nothing")
    check(t.store.reading.split == "Charger 33 W = battery 18 W + tablet and losses 15 W", t.store.reading.split ?? "nothing")
    check(limit([("auth=yes", "auth=no"), ("by=source", "by=third")])!.contains("did not pass Xiaomi's"), "English")
    PianoL10n.overrideIsChinese = true

    // The numbers as they are shown add up, whatever they are
    for i in 0..<400 {
      let input = 4000 + i * 137, pack = -3000 + (i * 7919) % (input + 3000)
      t.charge([("avg10s=33215", "avg10s=\(input)"), ("avg10s=18428", "avg10s=\(pack)")])
      let x = watts("充电器输入")!, y = (watts("充入电池") ?? 0) - (watts("电池放电") ?? 0), z = watts("平板用电和损耗")!
      check(abs(x - y - z) < 0.001 && abs(x - Double(input) / 1000) <= 0.051, "\(x) = \(y) + \(z)")
      if let split = t.store.reading.split {
        let n = split.matches(of: /[0-9]+/).map { Int($0.output)! }
        check(n.count == 3 && (n[0] == n[1] + n[2] || n[0] + n[1] == n[2]), split)
      }
    }

    // Each reason of the pump, and silence without one
    let same = ("best=3600-10000/4950,3600-11000/4850", "best=3600-10000/3950,3600-11000/3900")
    check(limit([same]) == "充电器现在最多给 33 W。", "an offer it began with: \(t.store.reading.limitSentence ?? "nothing")")
    check(limit([("3600-10000/3950,3600-11000/3900", "3600-11000/3000"), ("best=3600-10000/4950,3600-11000/4850", "best=3600-11000/3000"), ("3950mA", "3000mA"),
                 ("avg10s=33215", "avg10s=24800")]) == "充电器或充电线最多给 3 A，在现在的电压下是 25 W。", "3 A: \(t.store.reading.limitSentence ?? "nothing")")
    check(limit([("auth=yes", "auth=no"), ("ask=9340mV/3950mA", "ask=9340mV/3000mA")]) == unverified, "our own ceiling for other chargers")
    check(limit([("ask=9340mV/3950mA", "ask=9340mV/3000mA")]) == nil, "a verified one before its full budget")
    check(limit([("by=source", "by=third"), ("auth=yes", "auth=no")]) == unverified, "third")
    check(limit([("by=source", "by=skin")]) == warm && limit([("by=source", "by=pack-temp")]) == warm, "warm")
    check(limit([("by=source", "by=pack-temp"), ("tbat=365", "tbat=121")]) == cold && limit([("by=source", "by=row"), ("tbat=365", "tbat=170")]) == cold, "cold")
    check(limit([("by=source", "by=row"), ("tbat=365", "tbat=484")]) == warm, "the warm row")
    check(limit([("by=source", "by=row"), ("4073-4077mV", "4470-4481mV")]) == full && limit([("state=cc", "state=cv")]) == full, "nearly full")
    for quiet in ["row", "pack", "none"] { check(limit([("by=source", "by=" + quiet)]) == nil, quiet) }

    // Without the pump: the offer up to 9 V when the input is near it, and why the pump does not start
    let buck = [("state=cc gate=running", "state=idle gate=source"), ("rung=pump", "rung=PD 9 V"), (" by=source chgr=3", "")]
    let nine = [("3600-10000/3950,3600-11000/3900,5000/3000,9000/3000", "5000/3000,9000/2000"),
                ("best=3600-10000/4950,3600-11000/4850,5000/3000,9000/3000", "best=5000/3000,9000/2000")]
    check(limit(buck + nine + [("avg10s=33215", "avg10s=16900")]) == "充电器现在最多给 18 W。", "9 V, 2 A: \(t.store.reading.limitSentence ?? "nothing")")
    check(limit(buck + nine + [("avg10s=33215", "avg10s=12000")]) == nil, "9 V, 2 A, not reached")
    check(limit(buck + nine + [("avg10s=33215", "avg10s=12000"), ("gate=source", "gate=battery-temp")]) == warm, "a warm battery")
    check(limit(buck + nine + [("avg10s=33215", "avg10s=12000"), ("gate=source", "gate=soc")]) == full, "from 90 % on")
    check(limit(buck + [("best=3600-10000/4950,3600-11000/4850,5000/3000,9000/3000", "best=-"), ("avg10s=33215", "avg10s=7100")]) == nil, "a USB port has no list")

    // The battery helps: both give, and the offer is why
    _ = limit(buck + nine + [("avg10s=33215", "avg10s=17400"), ("avg10s=18428", "avg10s=-5200")])
    t.power.charging = false; t.read()
    check(t.store.reading.supply == .helping && t.store.reading.split == "充电器 17 W + 电池 5 W = 平板用电和损耗 22 W" &&
          t.store.reading.limitSentence == "充电器现在最多给 18 W。", "\(t.store.reading.split ?? "-") \(t.store.reading.limitSentence ?? "-")")
    // Stopped at the limit or on battery nothing is said, and the tablet's own use has its plain name
    t.charge(); t.power.charging = false; t.sample.battery.netMw = 0; t.read()
    check(t.store.reading.supply == .resting && t.store.reading.split == nil && t.store.reading.limitSentence == nil, "resting")
    t.charge(); t.power.online = false; t.power.charging = false; t.sample.battery = BatteryState(netMw: -6100, external: false); t.read()
    check(t.store.reading.power.map(\.title) == ["整机用电", "电池放电"] && t.store.reading.limitSentence == nil, "on battery: \(t.store.reading.power)")
    // A driver without these lines, and one that has no mean yet, leave the battery's own readings
    let plain = BatteryState(netMw: 16384, inputMw: 31882, loadMw: 15498)
    check(plain.averaged(MonitorParse.chargeState("health=0 health_source=default full_charge=1\n")).inputMw == 31882, "an older driver")
    check(plain.averaged(MonitorParse.chargeState("input-power: now=1 mW avg10s=0 mW (0 readings) battery=1 mW avg10s=0 mW (0 readings)")).netMw == 16384, "no reading yet")

    t.charge()
    let s = Stage(PianoPanelView(store: t.store), nil)
    check(s.node("panel.status").label.contains(lowered) && s.view.bounds.width == PianoPanelView.size.width, s.node("panel.status").label)
    print("PASS charging: the numbers add up; the offer, 3 A, other chargers, warm, cold, nearly full, nothing; on battery")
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

  /// The page in a window as high as its rows: what is below the edge, too.
  func whole(_ t: Tablet, _ name: String, dark: Bool = false) {
    Stage(PianoSettingsView(model: t.page, store: t.store) {}, CGSize(width: PianoSettingsView.size.width, height: 1180), dark: dark).picture(folder.appendingPathComponent("\(name).png"))
    print("  \(name)")
  }

  /// The guide's window on the tablet's screen, at its step for the lock.
  func guide(_ name: String, _ says: String, _ d: Display = Display(), _ set: (GuideStage) -> Void = { _ in }) {
    let area = CGRect(x: 0, y: 0, width: d.size.width, height: d.size.height - 30), f = PianoOnboardingWindowGeometry.targetFrame(for: area)
    let g = GuideStage(f.size, dark: d.dark), shape = RoundedRectangle(cornerRadius: 16, style: .continuous)
    g.go(.unlock); set(g); g.s.settle(0.6)
    check(g.text().contains(says), "\(name) shows something else: \(g.text())")
    let image = NSImage(size: f.size)
    image.addRepresentation(g.s.drawn())
    g.lift()
    let view = screen(d, Image(nsImage: image)
      .overlay(alignment: .topLeading) {
        HStack(spacing: 9) { ForEach([Color.red, .yellow, .green], id: \.self) { Circle().fill($0).frame(width: 14, height: 14) } }.padding(12)
      }
      .clipShape(shape).overlay(shape.strokeBorder(.primary.opacity(0.15), lineWidth: 0.5)).shadow(color: .black.opacity(0.35), radius: 30, y: 14)
      .offset(x: f.minX, y: 30 + area.maxY - f.maxY))
    Stage(view, d.size, dark: d.dark).picture(folder.appendingPathComponent("\(name).png"))
    print("  \(name)")
  }
  /// The capsule where it stands, over the wallpaper. Its glass is the window server's; here the blurred wallpaper under its tint.
  func hint(_ mode: PianoTouchMode, _ name: String, _ d: Display = Display()) {
    let capsule = PianoGlassHUDView(content: PianoHUDContent(icon: mode.symbolName, title: mode.hint.title, subtitle: mode.hint.subtitle))
    let size = NSHostingView(rootView: capsule).fittingSize, x = (d.size.width - size.width) / 2, y = d.size.height - 36 - size.height
    let view = screen(d, capsule
      .background { wall(d).blur(radius: 12, opaque: true).offset(x: -x, y: -y).frame(width: size.width, height: size.height, alignment: .topLeading).clipped()
        .overlay(.black.opacity(0.28)).clipShape(Capsule().inset(by: 8)) }
      .offset(x: x, y: y))
    Stage(view, d.size, dark: d.dark).picture(folder.appendingPathComponent("\(name).png"))
    print("  \(name)")
  }

  func hints(_ l: String) {
    for mode in PianoTouchMode.allCases {
      hint(mode, "hint-\(mode.rawString)-\(l)")
      hint(mode, "hint-\(mode.rawString)-800x534-\(l)", Display(size: CGSize(width: 800, height: 534)))
    }
    hint(.trackpad, "hint-trackpad-1068x1600-\(l)", Display(size: CGSize(width: 1068, height: 1600)))
    guide("guide-touch-\(l)", PianoL10n.s(en: "Four-finger double-tap anywhere", zh: "四指连点两下屏幕任意位置")) { $0.go(.touch) }
    let t = Tablet()
    section(t, .touch); window(t, "touch-\(l)")
  }

  func guides(_ l: String) {
    func t(_ en: String, _ zh: String) -> String { PianoL10n.s(en: en, zh: zh) }
    let sizes = ["": CGSize(width: 1600, height: 1068), "-upright": CGSize(width: 1068, height: 1600)]
    for (turn, size) in sizes {
      for dark in [false, true] {
        let d = Display(size: size, dark: dark), look = "\(turn)\(dark ? "-dark" : "")-\(l)"
        guide("guide-lock-1-draw\(look)", t("Draw a Pattern to Unlock", "画一个解锁手势"), d) { $0.draw(0, 1, 2, 5, lift: false) }
        guide("guide-lock-4-pin\(look)", t("Choose a PIN", "设一个数字 PIN"), d) { $0.lock.start(.pin); for c in "258".utf8 { $0.lock.type(c) } }
        guide("guide-lock-5-done\(look)", t("The pattern is set", "手势已设置"), d) { $0.draw(0, 1, 2, 5); $0.draw(0, 1, 2, 5) }
        if dark { continue }
        guide("guide-lock-2-again\(look)", t("Draw It Again", "再画一次确认"), d) { $0.draw(0, 1, 2, 5) }
        guide("guide-lock-3-differs\(look)", t("The two entries differ", "两次输入不一样"), d) { $0.draw(0, 1, 2, 5); $0.draw(0, 3, 6, 7) }
        guide("guide-lock-6-default-password\(look)", t("public default password", "公开的默认密码"), d) { $0.service.publicPassword = true; $0.draw(0, 1, 2, 5); $0.draw(0, 1, 2, 5) }
        guide("guide-lock-7-password\(look)", t("Confirm with the Mac", "用 Mac 登录密码"), d) { $0.service.wants = "x"; $0.draw(0, 1, 2, 5); $0.draw(0, 1, 2, 5) }
      }
    }
    let large = Display(size: CGSize(width: 800, height: 534))
    guide("guide-lock-1-draw-800x534-\(l)", t("Draw a Pattern to Unlock", "画一个解锁手势"), large)
    guide("guide-lock-4-pin-800x534-\(l)", t("Choose a PIN", "设一个数字 PIN"), large) { $0.lock.start(.pin) }
    guide("guide-lock-8-set-already-\(l)", t("Is Set Up", "已经设好了")) { $0.service.on = true; $0.service.pattern = true; $0.go(.touch); $0.go(.unlock) }
    guide("guide-lock-9-no-service-\(l)", t("not running", "没有运行")) { $0.service.runs = false; $0.go(.touch); $0.go(.unlock) }
  }

  func section(_ t: Tablet, _ s: PianoSettingsSection, lock: [String: Any]? = nil) {
    if let lock { Tablet.lockAnswer = lock }
    t.page.section = s
    if s == .lock { t.page.open(.lock); RunLoop.current.run(until: Date(timeIntervalSinceNow: 0.3)) }
  }

  func all(_ l: String) {
    hints(l)
    if ProcessInfo.processInfo.environment["ONLY_HINT"] != nil { return }
    guides(l)
    if ProcessInfo.processInfo.environment["ONLY_GUIDE"] != nil { return }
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
      t.charge(); t.power.timeToFullMin = 75; t.read()
      panel(t, "panel-charger-\(l)"); panel(t, "panel-charger-dark-\(l)", dark)
      section(t, .energy); window(t, "energy-charger-\(l)")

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
      for s in PianoSettingsSection.allCases where s != .lock { section(t, s); whole(t, "\(s.rawValue)-whole-\(l)") }
      for s in PianoSettingsSection.allCases where s != .lock { section(t, s); window(t, "\(s.rawValue)-dark-\(l)", dark) }
      (t.host.controls[2] as! Control).on = .needsAuthorization; section(t, .touch); t.page.hostChanged(); window(t, "touch-scroll-not-allowed-\(l)")
      t.host.newVersionHeadline = "拖动窗口跑满 120 Hz · 刷新率可切换到 144 Hz · 新的 Piano Monitor 界面 · PIN 一笔划过解锁"
      t.store.showUpdateAnswer(.available("1.3.5")); section(t, .update); window(t, "update-new-version-\(l)"); window(t, "update-new-version-dark-\(l)", dark)
      window(t, "update-new-version-800x534-\(l)", large)
      t.host.bootState!.pending = "HyperOS"; section(t, .boot); t.page.hostChanged(); window(t, "boot-pending-\(l)")
      t.store.powerSettingsAvailable = false; t.store.chargeLimitAvailable = false; section(t, .cover); window(t, "cover-no-service-\(l)")
      section(t, .energy); window(t, "energy-no-service-\(l)")
      t.host.info.systemVersion = PianoL10n.s(en: "v1.3.8 (sync pending)", zh: "v1.3.8（待同步）"); window(t, "sign-long-version-\(l)")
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
      for s in PianoSettingsSection.allCases where s != .lock {
        section(t, s)
        window(t, "\(s.rawValue)-1068x1600-\(l)", upright)
        window(t, "\(s.rawValue)-800x534-\(l)", large)
      }
      t.page.open(.display, at: "torch"); window(t, "display-torch-\(l)")
      t.page.open(.help, at: "author"); window(t, "help-sign-800x534-\(l)", large)
    }
  }
}
