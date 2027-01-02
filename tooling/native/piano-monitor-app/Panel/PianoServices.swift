// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
import AppKit
import Darwin
import IOKit
import SwiftUI

/// The panel's own hosting controller: the popover takes its size from it.
@MainActor
private final class PianoPanelController: NSHostingController<PianoPanelView> {
  convenience init(store: PianoControlCenterStore) {
    self.init(rootView: PianoPanelView(store: store))
    sizingOptions = [.preferredContentSize]
  }
}

// The menu bar, the panel and the settings window share MonitorModel's sample, history and session lifecycle.
@MainActor
final class PianoServices: NSObject, @preconcurrency PianoPanelServices {
  let monitor: MonitorModel
  private let boot = PanelBoot(probe: InstalledBootTargetProbe(), request: BootFlagClient.request)
  private let tabletUpdate = TabletUpdate()
  private var barSample: Sample?
  private var torchService: io_service_t = 0
  private var torchLevelMa: Int32 = -1
  private var torchNews: IONotificationPortRef?
  private var torchInterest: io_object_t = 0
  private var torchCheck: Task<Void, Never>?
  private var touchNews: IONotificationPortRef?
  private var touchInterest: io_object_t = 0
  private var powerSettingsToken: Int32 = -1
  private var panelOpen = false
  private let hosting: PianoPanelController
  let store: PianoControlCenterStore
  let settings: PianoSettingsWindow
  // The flight recorder writes to this tablet only; the feedback window is the one place that sends (Feedback/).
  let recorder = PianoLogRecorder()
  lazy var feedbackWindow = PianoFeedbackWindow(recorder: recorder)
  /// The guide's own: its first PIN or pattern needs no typed password where the service agrees.
  lazy var guideLock: PianoTouchLockModel = {
    let lock = PianoTouchLockModel(firstStart: true)
    lock.onChange = { [weak self] in
      self?.store.refreshUnlockStatusAsync()
      Task { [weak self] in await self?.settings.model.lock.refresh(); await self?.settings.model.face.refresh() }
    }
    return lock
  }()
  lazy var onboardingController = PianoOnboardingWindowController(store: store, lock: guideLock)
  var forceInitialOnboardingStep: PianoOnboardingStep? = nil

  weak var host: PianoPanelHost? {
    didSet {
      settings.model.host = host
      store.keepAwake = host?.controls.first { $0.identifier == "keep-awake" }.map { control in ({ control.state == .on }, { control.toggle() }) }
    }
  }

  convenience override init() { self.init(monitor: MonitorModel(), store: PianoControlCenterStore()) }

  init(monitor: MonitorModel, store: PianoControlCenterStore, community: PianoCommunityModel? = nil) {
    self.monitor = monitor
    self.store = store
    hosting = PianoPanelController(store: store)
    settings = PianoSettingsWindow(model: PianoSettingsModel(store: store, monitor: monitor, community: community))
    super.init()
    wire()
    watchTouchMode()
    var token: Int32 = -1
    let status = notify_register_dispatch(PS_NOTIFY_CHANGED, &token, DispatchQueue.main) { [weak self] _ in
      MainActor.assumeIsolated {
        self?.monitor.refreshPowerSettings()
        self?.changed()
      }
    }
    if status == UInt32(NOTIFY_STATUS_OK) { powerSettingsToken = token }
  }

  private func wire() {
    store.onSetChargeLimit = { [weak self] on in self?.change { $0.setChargeLimit(on) } }
    store.onSetAutoDeepSleep = { [weak self] on in self?.change { $0.setAutoDeepSleep(on) } }
    store.onSetAutoBrightness = { [weak self] on in self?.change { $0.setAutoBrightness(on) } }
    store.onSetLidSleep = { [weak self] on in self?.change { $0.setLidSleepOnBattery(on) } }
    store.onSetIsland = { [weak self] on in self?.setIsland(on) }
    store.onSetPowerKeyDisplayOff = { [weak self] on in self?.change { $0.setPowerKeyDisplayOff(on) } }
    store.onSetTorchLevel = { [weak self] ma in self?.setTorchLevel(ma) }
    store.onDismissPopover = { [weak self] in self?.host?.closePanel() }
    store.onCheckWirelessOTA = { [weak self] in
      guard let self else { return }
      if store.newVersion != nil { host?.askToUpgrade() } else { host?.checkForUpdates() }
    }
    store.onOpenFeedback = { [weak self] in self?.presentFeedback() }
    store.onOpenSettings = { [weak self] section, group in self?.settings.present(section, at: group) }
    store.onOpenTouchLock = { [weak self] method in
      self?.settings.present(.lock, method.flatMap(PianoTouchLockModel.Method.init))
    }
    store.onStateMutated = { [weak self] in self?.monitor.onSample?() }
    tabletUpdate.onChange = { [weak self] in self?.sync() }
    let page = settings.model
    page.lock.onChange = { [weak self] in
      self?.store.refreshUnlockStatusAsync()
      Task { [weak self] in await self?.settings.model.face.refresh() }   // without a PIN or a pattern the service forgets the face
    }
    page.onLook = { [weak self] in self?.look() }
    page.openGuide = { [weak self] in self?.presentOnboarding() }
    page.openFeedback = { [weak self] in self?.presentFeedback() }
  }

  /// PianoTouch says when the glass becomes a trackpad or a touch screen again, whoever did it. What it is now, at the start, is no change.
  private func watchTouchMode() {
    store.touchMode = store.readTouchMode()
    let touch = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoTouch"))
    guard touch != 0 else { return }
    defer { IOObjectRelease(touch) }
    guard let news = IONotificationPortCreate(kIOMainPortDefault) else { return }
    touchNews = news
    IONotificationPortSetDispatchQueue(news, .main)
    IOServiceAddInterestNotification(news, touch, kIOGeneralInterest, { context, _, _, _ in
      guard let context else { return }
      let services = Unmanaged<PianoServices>.fromOpaque(context).takeUnretainedValue()
      MainActor.assumeIsolated { _ = services.store.readTouchModeAgain() }
    }, Unmanaged.passUnretained(self).toOpaque(), &touchInterest)
  }

  private func setIsland(_ on: Bool) {
    guard !store.islandBusy else { return }
    store.islandBusy = true
    store.islandProblem = nil
    Task { [weak self] in
      guard let self else { return }
      let problem = await monitor.setDynamicIsland(on)
      store.islandBusy = false
      store.islandProblem = problem.map(PianoIslandAnswer.problem)
      changed()
    }
  }

  /// The daemon's answer sets what the rows show.
  private func change(_ setting: (MonitorModel) -> Void) {
    setting(monitor)
    changed()
  }
  private func changed() {
    sync()
    monitor.onSample?()
  }

  deinit {
    if powerSettingsToken != -1 { notify_cancel(powerSettingsToken) }
    if torchInterest != 0 { IOObjectRelease(torchInterest) }
    if let torchNews { IONotificationPortDestroy(torchNews) }
    if touchInterest != 0 { IOObjectRelease(touchInterest) }
    if let touchNews { IONotificationPortDestroy(touchNews) }
  }

  func barText(withClock clock: Bool, gpu: Bool, skin: Bool) -> String { barLabel(clock, gpu, skin).text }
  func barWidths(withClock clock: Bool, gpu: Bool, skin: Bool) -> String { barLabel(clock, gpu, skin).widthSample }
  private func barLabel(_ clock: Bool, _ gpu: Bool, _ skin: Bool) -> MenuLabel {
    guard let s = barSample else { return .fallback }
    let shown = ["showCPU": clock, "showGPU": gpu, "showTemp": skin]
    return MenuLabel.reading(sample: s, cpuMhz: s.clusters.compactMap(\.nowMhz).max(), includePower: false) { shown[$0] ?? false }
  }
  var islandShown: Bool { store.islandShown }
  var sampling: Bool { monitor.samplingInterval != nil }
  var watching: Bool { panelOpen || settings.model.seen && settings.model.section == .energy }
  var updateOffered: Bool { tabletUpdate.state.available != nil }
  var panelController: NSViewController { hosting }
  func fitPanel(_ available: CGFloat) {
    if store.panelRoom != available { store.panelRoom = available }
  }
  func screenChanged() { settings.screenChanged() }

  private func openTorch() {
    guard torchService == 0 else { return }
    torchService = pianoTorchOpen()
    refreshTorchLevel()
    // The driver lights the lamp after its answer and then says so: a second press must know that the light is on by now.
    guard torchService != 0, let news = IONotificationPortCreate(kIOMainPortDefault) else { return }
    torchNews = news
    IONotificationPortSetDispatchQueue(news, .main)
    IOServiceAddInterestNotification(news, torchService, kIOGeneralInterest, { context, _, type, _ in
      guard let context else { return }
      let services = Unmanaged<PianoServices>.fromOpaque(context).takeUnretainedValue()
      MainActor.assumeIsolated {
        if type == pianoTorchTerminated { services.closeTorch() } else { services.refreshTorchLevel() }
        services.sync()
      }
    }, Unmanaged.passUnretained(self).toOpaque(), &torchInterest)
  }

  private func closeTorch() {
    if torchInterest != 0 { IOObjectRelease(torchInterest); torchInterest = 0 }
    if let news = torchNews { IONotificationPortDestroy(news); torchNews = nil }
    if torchService != 0 {
      IOObjectRelease(torchService)
      torchService = 0
    }
    torchLevelMa = -1
  }

  private func refreshTorchLevel() {
    torchLevelMa = torchService != 0 ? Int32(pianoTorchLevel(torchService)) : -1
  }

  func startSampling(_ tick: @escaping () -> Void) { monitor.onSample = tick }
  func setClosedInterval(_ seconds: Double) { monitor.setClosedInterval(seconds) }

  func setPanelOpen(_ open: Bool) {
    panelOpen = open
    if open { store.panelOpens() }
    look()
  }

  /// The panel or the window came up, went away, or shows another page: read what it shows, and drop the fast clock with the last of them.
  private func look() {
    let shown = panelOpen || settings.model.seen
    if shown {
      openTorch()
      monitor.refreshPowerSettings()
      store.refreshLocalControls()
      settings.model.hostChanged()
      if settings.model.section == .boot { host?.refreshBoot() }
      if settings.model.section == .touch { settings.model.pen.refresh() }
      if settings.model.section == .help, settings.model.seen { settings.model.community.refresh() }
      Task { await tabletUpdate.refresh() }
      sync()
    }
    monitor.setPopoverOpen(watching)
    if !shown { closeTorch() }
  }

  func controlsChanged() {
    let on = store.keepAwake?.isOn() ?? false
    if store.keepAwakeOn != on { store.keepAwakeOn = on }
    settings.model.hostChanged()
  }

  func showUpdateCheck(_ state: ErhaiUpdateState, version: String?) {
    let version = version ?? ""
    switch state {
    case .checking: store.showUpdateAnswer(.checking)
    case .upToDate: store.showUpdateAnswer(.upToDate(version))
    case .available: store.showUpdateAnswer(.available(version))
    case .failed: store.showUpdateAnswer(.failed)
    default: store.showUpdateAnswer(.idle)
    }
  }

  func presentOnboardingIfNeeded() {
    if let step = forceInitialOnboardingStep {
      onboardingController.present(initialStep: step)
      return
    }
    onboardingController.presentIfNeededOnFirstLogin()
  }

  func presentOnboarding() {
    onboardingController.present(initialStep: .hello)
  }

  func presentFeedback() {
    feedbackWindow.present()
  }

  func setTorchLevel(_ milliamps: Int32) {
    torchCheck?.cancel()
    store.torchProblem = nil
    if torchService == 0 { openTorch() }
    guard torchService != 0 else {
      store.torchProblem = PianoTorchAnswer.noDriver
      return
    }
    let kr = TorchCommands.set(torchService, milliamps)
    if kr == KERN_SUCCESS { refreshTorchLevel() } else { store.torchProblem = PianoTorchAnswer.problem(result: kr, state: torchState()) }
    changed()
    guard kr == KERN_SUCCESS, milliamps > 0 else { return }
    // The driver says yes first and lights the lamp then, and looks at it once a second: what is dark after that had no effect.
    torchCheck = Task { [weak self] in
      try? await Task.sleep(for: .milliseconds(1500))
      guard let self, !Task.isCancelled, torchService != 0 else { return }
      refreshTorchLevel()
      store.torchProblem = torchLevelMa > 0 ? PianoTorchAnswer.warning(state: torchState()) : PianoTorchAnswer.problem(result: kr, state: torchState())
      sync()
    }
  }

  private func torchState() -> String? {
    IORegistryEntryCreateCFProperty(torchService, "piano-torch-state" as CFString, kCFAllocatorDefault, 0)?.takeRetainedValue() as? String
  }

  func checkMaintUpgradeReady(withBatteryPercent percent: Int32, hasBattery: Bool, onAC: Bool) -> String? {
    boot.checkMaintUpgradeReady(batteryPercent: hasBattery ? Int(percent) : nil,
                                hasBattery: hasBattery,
                                onAC: onAC)
  }

  func inspectSharedVolume(withOutGib outGib: UnsafeMutablePointer<Int32>?,
                           outDefaultKeep: UnsafeMutablePointer<ObjCBool>?) -> Bool {
    let info = PanelBoot.inspectSharedVolume()
    if let outGib { outGib.pointee = Int32(info.gib) }
    if let outDefaultKeep { outDefaultKeep.pointee = ObjCBool(info.defaultKeep) }
    return info.present
  }

  func stageMaintUpgrade(forVersion version: String?,
                         keepShared: NSNumber?,
                         completion: @escaping (Bool, Bool, String?) -> Void) {
    let ver = (version?.isEmpty == false) ? version : nil
    let keep = keepShared?.boolValue
    let req: (String, String?) -> BootFlagReply = { op, val in BootFlagClient.request(op: op, value: val) }
    let stageReq: (String?, Bool?) -> BootFlagReply = { v, k in BootFlagClient.stageUpdate(version: v, keepShared: k) }
    Task.detached(priority: .userInitiated) {
      let probe = InstalledBootTargetProbe()
      let workerBoot = PanelBoot(probe: probe, request: req, stageRequest: stageReq)
      let result = workerBoot.stageMaintUpgrade(version: ver, keepShared: keep)
      await MainActor.run {
        completion(result.ok, result.unsupported, result.ok ? nil : result.error)
      }
    }
  }

  func performMaintUpgrade() -> String? {
    boot.performMaintUpgrade()
  }

  func loginEnabled(_ enabled: Bool) -> String? {
    do { try LoginItems.setMainEnabled(enabled); return nil }
    catch { return error.localizedDescription }
  }
  func readBootState() -> PianoBootState { boot.snapshot() }
  func performBoot(_ identifier: String, persistent: Bool) -> String? {
    boot.perform(identifier, persistent: persistent)
  }

  func update(_ samples: UnsafeMutablePointer<PianoSamples>) {
    let s = monitor.sample
    recorder.record(s)
    barSample = s
    Self.merge(s.battery, into: &samples.pointee.power)
    guard panelOpen || settings.model.seen else { return }
    if torchService != 0 { refreshTorchLevel() }
    if settings.model.seen, settings.model.section == .touch { settings.model.pen.refresh() }
    sync()
    guard watching else { return }   // the bar's samples leave out what its item does not show
    let hz = MonitorRead.sysctlString("machdep.piano_dpu_idle_state").flatMap(Self.selectedHz) ?? 0
    let reading = PianoReading(sample: s, samples: samples.pointee, hz: hz)
    if store.reading != reading { store.reading = reading }
  }

  private func sync() {
    func set<T: Equatable>(_ path: ReferenceWritableKeyPath<PianoControlCenterStore, T>, _ value: T) {   // an equal value draws nothing
      if store[keyPath: path] != value { store[keyPath: path] = value }
    }
    let p = monitor.powerSettings
    set(\.powerSettingsAvailable, p.ok)
    set(\.powerSettingsError, p.error.isEmpty ? nil : p.error)
    set(\.chargeLimitAvailable, p.ok)
    set(\.chargeLimitOn, p.chargeLimit)
    set(\.lidSleepOnBattery, p.lidSleepOnBattery)
    set(\.powerKeyDisplayOff, p.powerKeyDisplayOff)
    set(\.autoBrightnessOn, p.autoBrightness)
    set(\.autoDeepSleepOn, p.autoDeepSleep)
    set(\.islandOn, p.dynamicIsland)
    set(\.torchAvailable, torchService != 0 && torchLevelMa >= 0)
    set(\.torchLevelMa, max(0, torchLevelMa))
    set(\.updateAvailableVersion, tabletUpdate.state.available)
    set(\.updateFailure, tabletUpdate.state.failure)
  }

  /// selected_hz= of machdep.piano_dpu_idle_state: the chosen rate, not the 30 Hz of a still picture (hz=). Absent while the
  /// driver's idle refresh is off.
  static func selectedHz(_ text: String) -> Double? {
    for word in text.split(separator: " ") where word.hasPrefix("selected_hz=") {
      if let hz = Double(word.dropFirst("selected_hz=".count)), hz >= 1 { return hz }
    }
    return nil
  }

  static func merge(_ b: BatteryState, into power: inout ErhaiPowerSample) {
    if let input = b.inputMw { power.inputW = input / 1000 }
    if let pack = b.packWatts { power.batteryW = pack }
    if let system = b.sysWatts { power.loadW = system }
    if let v = b.vbusMv { power.inputMv = UInt32(clamping: Int(v)) }
    if let a = b.ibusMa { power.inputMa = UInt32(clamping: Int(a)) }
  }
}

/// Why the choice of the Dynamic Island was not kept. ANSWER is piano-update's own line.
enum PianoIslandAnswer {
  static func problem(_ answer: String) -> String {
    if answer.contains("an update is being prepared") {
      return PianoL10n.s(en: "An update is being prepared. Change this afterwards", zh: "正在准备更新，请等它完成后再改")
    }
    return PianoL10n.s(en: "Not changed: the start menu could not be written. Try again, or send feedback", zh: "没有改成：启动菜单没能写入。请再试一次，或提交反馈")
  }
}

/// Why a press on the flashlight had no effect, in one line. STATE is the driver's own line, piano-torch-state (package/PianoTorch).
enum PianoTorchAnswer {
  static var noDriver: String { PianoL10n.s(en: "The flashlight driver is not running", zh: "手电筒驱动没有运行") }

  /// The current is on, but the chip finds no lamp on it: the driver leaves it on and says so (torch.md, "Guard").
  static func warning(state: String?) -> String? {
    guard let state, state.hasPrefix("on "), let told = state.range(of: "the module reports "), state[told.upperBound...].contains("OPEN") else { return nil }
    return PianoL10n.s(en: "On, but the chip finds no lamp connected", zh: "已打开，但芯片检测不到灯珠")
  }

  static func problem(result: kern_return_t, state: String?) -> String {
    let state = state ?? "starting"
    if result == kIOReturnNotPrivileged || state.contains("console user changed") {
      return PianoL10n.s(en: "Another user has the screen now", zh: "现在是另一个用户在使用屏幕")
    }
    if state.contains("over-temperature") { return PianoL10n.s(en: "The light is too hot. Try again in a few minutes", zh: "手电筒过热，请过几分钟再试") }
    if state.contains("short-circuit") { return PianoL10n.s(en: "The light's chip reports a short circuit", zh: "手电筒芯片报告短路，已关灯") }
    if state.contains("piano-torch=1") { return PianoL10n.s(en: "Switched off by a boot argument", zh: "启动参数关掉了手电筒") }
    if state.hasPrefix("starting") { return PianoL10n.s(en: "Not ready yet, try again shortly", zh: "手电筒还没有准备好，请稍后再试") }
    // Another processor's chip, another chip or another layout (PianoTorch's survey): a restart changes none of them.
    if state.hasPrefix("unavailable"), ["another execution environment", "TYPE is not", "APID map", "arbiter v7"].contains(where: state.contains) {
      return PianoL10n.s(en: "Not supported on this tablet yet. Send feedback", zh: "暂不支持这台平板的手电筒，请提交反馈")
    }
    if state.hasPrefix("unavailable") { return PianoL10n.s(en: "The light's chip did not answer. Restart the tablet", zh: "手电筒芯片没有回应，请重启平板") }
    if ["unconfirmed", "failed", "could not be read", "enables differ"].contains(where: state.contains) {
      return PianoL10n.s(en: "The light's chip did not take it. Press again", zh: "手电筒芯片没有接受命令，请再按一次")
    }
    return PianoL10n.s(en: "The light did not come on. Press again", zh: "灯没有亮，请再按一次")
  }
}
