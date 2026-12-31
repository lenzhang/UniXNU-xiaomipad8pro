// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
import AppKit
import Darwin
import IOKit
import SwiftUI

// Reads installed enhancement pack metadata without root or network.
private struct PackInfo {
  let installed: Bool
  let version: String?
  let detail: String

  static func read(name: String, abiKey: String, abiLabel: String) -> PackInfo {
    let manifestPath = "/private/var/piano/userland/files/\(name)/manifest.json"
    if let data = FileManager.default.contents(atPath: manifestPath),
       let obj = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any] {
      let ver = obj["version"] as? String
      let abi = (obj["abi_requirements"] as? [String: Any])?[abiKey] as? Int
      let versionText = ver.map { $0.hasPrefix("v") ? $0 : "v\($0)" } ?? "已安装"
      let detail = abi.map { "\(versionText) · \(abiLabel) \($0)" } ?? versionText
      return PackInfo(installed: true, version: versionText, detail: detail)
    }
    if name == "directmetal" {
      let bundleExists = FileManager.default.fileExists(atPath: "/private/var/ngpu/app-library/Frameworks/NativeAdrenoMetal6.bundle") ||
                         FileManager.default.fileExists(atPath: "/Library/GPUBundles/NativeAdrenoMetal6.bundle")
      if bundleExists {
        return PackInfo(installed: true, version: "内置", detail: "随系统内置 · \(abiLabel) 6")
      }
    } else if FileManager.default.fileExists(atPath: "/usr/local/libexec/piano-aned-helper") {
      return PackInfo(installed: true, version: "内置", detail: "随系统内置 · \(abiLabel) 2")
    }
    return PackInfo(installed: false, version: nil, detail: "未安装 · 可一键热更")
  }
}

// The menu and the five-minute view share MonitorModel's sample, history and session lifecycle.
@MainActor
final class PianoServices: NSObject, @preconcurrency PianoPanelServices {
  private let monitor = MonitorModel()
  private let boot = PanelBoot(probe: InstalledBootTargetProbe(), request: BootFlagClient.request)
  private let tabletUpdate = TabletUpdate()
  private var clocks = MenuLabel.fallback
  private var torchService: io_service_t = 0
  private var torchLevelMa: Int32 = -1
  private var metalPack = PackInfo(installed: false, version: nil, detail: "未检测")
  private var inferPack = PackInfo(installed: false, version: nil, detail: "未检测")
  private var lastBootflagSummary: String?
  private var powerSettingsToken: Int32 = -1
  let liveState = PianoLiveState()
  let controlCenterStore = PianoControlCenterStore()
  // The flight recorder writes to this tablet only; the feedback window is the one place that sends (Feedback/).
  let recorder = PianoLogRecorder()
  lazy var feedbackWindow = PianoFeedbackWindow(recorder: recorder)
  lazy var touchLockWindow = PianoTouchLockWindow()
  lazy var onboardingController = PianoOnboardingWindowController(store: controlCenterStore)
  var forceInitialOnboardingStep: PianoOnboardingStep? = nil

  override init() {
    super.init()
    wireControlCenterActions()
    var token: Int32 = -1
    let status = notify_register_dispatch(PS_NOTIFY_CHANGED, &token, DispatchQueue.main) { [weak self] _ in
      MainActor.assumeIsolated {
        guard let self else { return }
        self.monitor.refreshPowerSettings()
        self.syncLiveState(details: nil)
        self.monitor.onSample?()
      }
    }
    if status == UInt32(NOTIFY_STATUS_OK) { powerSettingsToken = token }
  }

  private func wireControlCenterActions() {
    controlCenterStore.onSetChargeLimit = { [weak self] enabled in
      self?.setChargeLimit(enabled)
    }
    controlCenterStore.onSetAutoDeepSleep = { [weak self] enabled in
      self?.setAutoDeepSleep(enabled)
    }
    controlCenterStore.onSetAutoBrightness = { [weak self] enabled in
      self?.setAutoBrightness(enabled)
    }
    controlCenterStore.onSetTorchLevel = { [weak self] ma in
      self?.setTorchLevel(ma)
    }
    controlCenterStore.onReplayOnboarding = { [weak self] in
      self?.presentOnboarding()
    }
    controlCenterStore.onReportProblem = { [weak self] in
      self?.presentFeedback()
    }
    controlCenterStore.onOpenTouchLock = { [weak self] method in
      guard let self else { return }
      self.touchLockWindow.model.onChange = { [weak self] in self?.controlCenterStore.refreshUnlockStatusAsync() }
      self.touchLockWindow.present(method.flatMap(PianoTouchLockModel.Method.init))
    }
    controlCenterStore.onStateMutated = { [weak self] in
      self?.monitor.onSample?()
    }
  }

  deinit {
    if powerSettingsToken != -1 { notify_cancel(powerSettingsToken) }
  }

  var barText: String { clocks.text }
  var barWidthSample: String { clocks.widthSample }
  var sampling: Bool { monitor.samplingInterval != nil }

  var controlCenterView: NSView? { hosted(PianoLiquidGlassControlCenterView(store: controlCenterStore)) }
  var historyView: NSView { hosted(PianoHistory(model: monitor)) }
  var actionsView: NSView? { nil }

  private func hosted(_ content: some View) -> NSView {
    let view = NSHostingView(rootView: content)
    view.sizingOptions = [.intrinsicContentSize]
    return view
  }

  private func openTorch() {
    guard torchService == 0 else { return }
    torchService = pianoTorchOpen()
    refreshTorchLevel()
  }

  private func closeTorch() {
    if torchService != 0 {
      IOObjectRelease(torchService)
      torchService = 0
    }
    torchLevelMa = -1
  }

  private func refreshTorchLevel() {
    if torchService == 0 { torchService = pianoTorchOpen() }
    torchLevelMa = torchService != 0 ? Int32(pianoTorchLevel(torchService)) : -1
  }

  private func refreshPacks() {
    metalPack = PackInfo.read(name: "directmetal", abiKey: "a830_user_client", abiLabel: "A830 ABI")
    inferPack = PackInfo.read(name: "directinfer", abiKey: "piano_ane_control", abiLabel: "ABI")
  }

  func startSampling(_ tick: @escaping () -> Void) { monitor.onSample = tick }
  func setClosedInterval(_ seconds: Double) { monitor.setClosedInterval(seconds) }

  func setPanelOpen(_ open: Bool) {
    if open {
      openTorch()
      refreshPianoExtras()
      Task { await tabletUpdate.refresh() }
    } else {
      closeTorch()
    }
    monitor.setPopoverOpen(open)
  }

  func refreshPianoExtras() {
    monitor.refreshPowerSettings()
    refreshTorchLevel()
    refreshPacks()
    controlCenterStore.refreshLocalControls()
  }

  func setChargeLimit(_ enabled: Bool) {
    monitor.setChargeLimit(enabled)
    syncLiveState(details: nil)
    monitor.onSample?()
  }

  func setLidSleepOnBattery(_ sleepOnBattery: Bool) {
    monitor.setLidSleepOnBattery(sleepOnBattery)
    syncLiveState(details: nil)
    monitor.onSample?()
  }

  func setPowerKeyDisplayOff(_ displayOff: Bool) {
    monitor.setPowerKeyDisplayOff(displayOff)
    syncLiveState(details: nil)
    monitor.onSample?()
  }

  func setAutoBrightness(_ enabled: Bool) {
    monitor.setAutoBrightness(enabled)
    syncLiveState(details: nil)
    monitor.onSample?()
  }

  func setAutoDeepSleep(_ enabled: Bool) {
    monitor.setAutoDeepSleep(enabled)
    syncLiveState(details: nil)
    monitor.onSample?()
  }

  @objc(setControlCenterCallbacksWithDismiss:checkOTA:)
  func setControlCenterCallbacksWithDismiss(_ dismiss: @escaping () -> Void, checkOTA: @escaping () -> Void) {
    controlCenterStore.onDismissPopover = dismiss
    controlCenterStore.onCheckWirelessOTA = checkOTA
  }

  func showUpdateCheck(_ state: ErhaiUpdateState, version: String?) {
    let version = version ?? ""
    switch state {
    case .checking: controlCenterStore.showUpdateAnswer(.checking)
    case .upToDate: controlCenterStore.showUpdateAnswer(.upToDate(version))
    case .available: controlCenterStore.showUpdateAnswer(.available(version))
    case .failed: controlCenterStore.showUpdateAnswer(.failed)
    default: controlCenterStore.showUpdateAnswer(.idle)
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
    if torchService == 0 { openTorch() }
    guard torchService != 0 else { return }
    let kr = TorchCommands.set(torchService, milliamps)
    if kr == KERN_SUCCESS {
      refreshTorchLevel()
    }
    syncLiveState(details: nil)
    monitor.onSample?()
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
  func setUpdateRequest(_ request: @escaping () -> Void) {
    tabletUpdate.onRequest = request
    tabletUpdate.onChange = { [weak self] in
      self?.syncLiveState(details: nil)
      self?.monitor.onSample?()
    }
  }
  func installUpdate(_ done: @escaping (String?) -> Void) {
    Task { done(await tabletUpdate.install()) }
  }
  func bootState() -> PianoBootState {
    let state = boot.snapshot()
    lastBootflagSummary = state.status
    liveState.bootflagSummary = state.status
    return state
  }
  func performBoot(_ identifier: String, persistent: Bool) -> String? {
    boot.perform(identifier, persistent: persistent)
  }

  func update(_ details: UnsafeMutablePointer<ErhaiPanelDetails>,
              power: UnsafeMutablePointer<ErhaiPowerSample>) {
    let s = monitor.sample
    recorder.record(s)
    clocks = MenuLabel.reading(sample: s, cpuMhz: s.clusters.compactMap(\.nowMhz).max(),
                               defaults: .standard, includePower: false)
    Self.merge(s, into: &details.pointee, power: &power.pointee)
    if torchService != 0 { refreshTorchLevel() }
    syncLiveState(details: details.pointee)
  }

  private func syncLiveState(details: ErhaiPanelDetails?) {
    let s = monitor.sample
    let ls = liveState
    let ps = monitor.powerSettings
    ls.chargeLimitAvailable = ps.ok
    ls.chargeLimitOn = ps.chargeLimit
    ls.chargeLimitHeld = s.battery.held
    ls.powerSettingsAvailable = ps.ok
    ls.powerSettingsKernelOk = ps.kernelOk
    ls.lidSleepOnBattery = ps.lidSleepOnBattery
    ls.powerKeyDisplayOff = ps.powerKeyDisplayOff
    ls.autoBrightnessOn = ps.autoBrightness
    ls.autoDeepSleepOn = ps.autoDeepSleep
    ls.backlightRequested = Int32(ps.backlightRequested)
    ls.powerSettingsError = ps.error.isEmpty ? nil : ps.error
    ls.chargePath = s.battery.path
    ls.keyboardLinkFailed = s.keyboardLinkFailed
    ls.powerState = s.powerState

    ls.gpuValid = s.gpu.have
    ls.gpuMhz = s.gpu.mhz
    ls.gpuLevel = Int32(s.gpu.lvl)
    ls.gpuCapMhz = s.gpu.capMhz
    ls.gpuWhy = s.gpu.why
    ls.gpuTempValid = s.gpu.have
    ls.gpuTempC = s.gpu.have ? s.gpu.rawDC / 10.0 : 0.0
    if let skin = s.skinMC {
      ls.skinTempValid = true
      ls.skinTempC = skin / 1000.0
    } else {
      ls.skinTempValid = false
    }
    if let batt = s.battMC {
      ls.battTempValid = true
      ls.battTempC = batt / 1000.0
    } else {
      ls.battTempValid = false
    }
    if let d = details, d.displayRefreshHz >= 1.0 {
      ls.displayRefreshValid = true
      ls.displayRefreshHz = d.displayRefreshHz
    } else {
      ls.displayRefreshValid = false
    }

    ls.clusterSummaries = s.clusters.map { c in
      "c\(c.id) \(MenuLabel.ghz(c.nowMhz ?? 0))"
    }
    if s.clusters.count >= 2 {
      // SM8750: c0 is Perf (6-core), c1 is Prime (2-core).
      ls.cpuPerfMhz = s.clusters[0].nowMhz ?? 0
      ls.cpuPrimeMhz = s.clusters[1].nowMhz ?? 0
    } else {
      ls.cpuPerfMhz = s.clusters.first?.nowMhz ?? 0
      ls.cpuPrimeMhz = 0
    }
    ls.panelHz = MonitorRead.sysctlString("machdep.piano_dpu_idle_state").flatMap(Self.selectedHz) ?? 0
    ls.policyText = s.policy.isEmpty ? nil : s.policy

    ls.torchAvailable = torchService != 0 && torchLevelMa >= 0
    ls.torchLevelMa = torchLevelMa > 0 ? torchLevelMa : 0

    ls.directMetalInstalled = metalPack.installed
    ls.directMetalVersion = metalPack.version
    ls.directMetalDetail = metalPack.detail
    ls.directInferInstalled = inferPack.installed
    ls.directInferVersion = inferPack.version
    ls.directInferDetail = inferPack.detail

    ls.updateAvailableText = tabletUpdate.state.available
    ls.updateFailureText = tabletUpdate.state.failure
    ls.bootflagSummary = lastBootflagSummary
    controlCenterStore.syncFromLiveState(ls)
  }

  /// selected_hz= of machdep.piano_dpu_idle_state: the chosen rate, not the 30 Hz of a still picture (hz=). Absent while the
  /// driver's idle refresh is off.
  static func selectedHz(_ text: String) -> Double? {
    for word in text.split(separator: " ") where word.hasPrefix("selected_hz=") {
      if let hz = Double(word.dropFirst("selected_hz=".count)), hz >= 1 { return hz }
    }
    return nil
  }

  static func merge(_ s: Sample, into d: inout ErhaiPanelDetails, power: inout ErhaiPowerSample) {
    if !s.clusters.isEmpty {
      d.available.insert(.clusterFreq)
      withUnsafeMutableBytes(of: &d.clusters) { raw in
        let slots = raw.bindMemory(to: ErhaiClusterInfo.self)
        let clusters = s.clusters.prefix(slots.count)
        d.clusterCount = UInt32(clusters.count)
        for (i, c) in clusters.enumerated() {
          slots[i] = ErhaiClusterInfo(cores: 0, freqValid: ObjCBool(c.nowMhz != nil), mhz: c.nowMhz ?? 0,
                                      limitMhz: c.limitMhz ?? c.ceilMhz ?? 0)
        }
      }
    }
    if let skin = s.skinMC { d.skinTempValid = true; d.skinTempC = skin / 1000 }
    if s.gpu.have {
      d.gpuTempValid = true
      d.gpuTempC = s.gpu.rawDC / 10
      d.gpuFreqValid = true
      d.gpuMaxMhz = s.gpu.capMhz
    }
    let b = s.battery
    if let input = b.inputMw { power.inputW = input / 1000 }
    if let pack = b.packWatts { power.batteryW = pack }
    if let system = b.sysWatts { power.loadW = system }
    if let v = b.vbusMv { power.inputMv = UInt32(clamping: Int(v)) }
    if let a = b.ibusMa { power.inputMa = UInt32(clamping: Int(a)) }
  }
}

private struct PianoHistory: View {
  let model: MonitorModel

  var body: some View {
    VStack(alignment: .leading, spacing: 8) {
      Row(title: "CPU 5 分钟趋势",
          value: model.sample.clusters.isEmpty
            ? "—"
            : model.sample.clusters.map { "c\($0.id) \(MenuLabel.ghz($0.nowMhz ?? 0))" }.joined(separator: "  "),
          history: model.history, metric: \.cpuMhz, unit: "MHz")
      Row(title: "GPU 5 分钟趋势",
          value: model.sample.gpu.have ? String(format: "%.0f MHz", model.sample.gpu.mhz) : "—",
          history: model.history, metric: \.gpuMhz, unit: "MHz")
      Row(title: "系统功耗 5 分钟趋势",
          value: model.sample.battery.systemDetail,
          history: model.history, metric: \.watts, unit: "W")
    }
    .frame(width: CGFloat(kInnerWidth - 2 * kInset), alignment: .leading)
    .fixedSize(horizontal: false, vertical: true)
  }
}

struct Row: View {
  let title: String
  let value: String
  let history: [HistoryPoint]
  let metric: (HistoryPoint) -> Double?
  let unit: String

  var body: some View {
    VStack(alignment: .leading, spacing: 2) {
      HStack {
        Text(title).font(.caption2).bold()
        Spacer()
        Text(value).font(.system(size: 10, design: .monospaced))
      }
      Sparkline(history: history, metric: metric)
        .frame(height: 22)
        .background(.quinary, in: RoundedRectangle(cornerRadius: 4))
    }
  }
}

/* the 5-minute sparkline: a polyline over the history ring, autoscaled */
struct Sparkline: View {
  let history: [HistoryPoint]
  let metric: (HistoryPoint) -> Double?

  var body: some View {
    Canvas { ctx, size in
      guard history.count >= 2, let last = history.last else { return }
      let values = history.compactMap(metric)
      var lo = values.min() ?? 0, hi = values.max() ?? 1
      if hi - lo < 0.001 { lo -= 0.5; hi += 0.5 }
      let range = hi - lo
      let duration = MonitorModel.historyDuration
      let start = last.time - duration
      var path = Path()
      var newSegment = true
      for point in history {
        guard let value = metric(point) else { newSegment = true; continue }
        let x = size.width * CGFloat(start.duration(to: point.time) / duration)
        let y = size.height * (1 - CGFloat((value - lo) / range)) * 0.9 + size.height * 0.05
        let p = CGPoint(x: x, y: y)
        if newSegment { path.move(to: p); newSegment = false } else { path.addLine(to: p) }
      }
      ctx.stroke(path, with: .color(.accentColor), style: StrokeStyle(lineWidth: 1.2, lineJoin: .round))
    }
  }
}
