// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// Copyright (c) 2026, Leo Zhang. All rights reserved.
//
// Unified macOS 27 Liquid Glass Quick-Control Center & Floating Capsule HUD for PianoMonitor
// (Xiaomi Pad 8 Pro, piano / SM8750). Adapted from GuangYiDing/OPPO-Pad-Mini-macOS-Release
// tools/tablet/OPDTouchControl/OPDLiquidGlassUI.swift (BSD-2-Clause-Patent).

import AppKit
import Combine
import CoreGraphics
import Darwin
import Foundation
import IOKit
import IOKit.pwr_mgt
import SwiftUI

private let kPianoBlue = Color(red: 0.06, green: 0.52, blue: 1.0)
private let kPianoGlassTint = Color.black.opacity(0.18)

// MARK: - macOS 27 Liquid Glass View Modifier (with <26 fallback)

extension View {
  @ViewBuilder
  func pianoLiquidGlassCard(cornerRadius: CGFloat = 14, activeTint: Color? = nil) -> some View {
    if #available(macOS 26.0, *) {
      self.glassEffect(
        .regular.tint(activeTint ?? Color.primary.opacity(0.04)),
        in: RoundedRectangle(cornerRadius: cornerRadius, style: .continuous)
      )
    } else {
      self
        .background(
          (activeTint ?? Color.primary.opacity(0.07)),
          in: RoundedRectangle(cornerRadius: cornerRadius, style: .continuous)
        )
        .overlay(
          RoundedRectangle(cornerRadius: cornerRadius, style: .continuous)
            .stroke(Color.primary.opacity(0.12), lineWidth: 0.6)
        )
    }
  }

  @ViewBuilder
  func pianoLiquidGlassCapsule(tint: Color = kPianoGlassTint) -> some View {
    if #available(macOS 26.0, *) {
      self.glassEffect(.clear.tint(tint), in: .capsule)
    } else {
      self
        .background(.ultraThinMaterial, in: Capsule())
        .overlay(Capsule().stroke(Color.white.opacity(0.22), lineWidth: 0.8))
    }
  }
}

// MARK: - Floating Clear Liquid Glass Capsule HUD

struct PianoHUDContent: Equatable {
  let icon: String
  let title: String
  let subtitle: String
}

private struct PianoGlassHUDView: View {
  let content: PianoHUDContent

  var body: some View {
    HStack(spacing: 12) {
      ZStack {
        Circle()
          .fill(Color.white)
          .frame(width: 38, height: 38)
        Image(systemName: content.icon)
          .font(.system(size: 17, weight: .semibold))
          .foregroundStyle(kPianoBlue)
      }
      VStack(alignment: .leading, spacing: 2) {
        Text(content.title)
          .font(.system(size: 14.5, weight: .semibold))
          .foregroundStyle(.white)
          .shadow(color: .black.opacity(0.28), radius: 2, y: 0.5)
        Text(content.subtitle)
          .font(.system(size: 11, weight: .medium))
          .foregroundStyle(.white.opacity(0.86))
          .shadow(color: .black.opacity(0.24), radius: 2, y: 0.5)
          .lineLimit(1)
      }
      Spacer(minLength: 4)
    }
    .padding(.leading, 12)
    .padding(.trailing, 18)
    .frame(width: 308, height: 62)
    .pianoLiquidGlassCapsule(tint: Color.black.opacity(0.28))
    .padding(8)
    .environment(\.colorScheme, .dark)
  }
}

@MainActor
final class PianoGlassHUDController {
  private var panel: NSPanel?
  private var hosting: NSHostingView<PianoGlassHUDView>?
  private var hideTimer: Timer?

  private func ensurePanel() {
    guard panel == nil else { return }
    let rect = NSRect(x: 0, y: 0, width: 324, height: 78)
    let p = NSPanel(
      contentRect: rect,
      styleMask: [.borderless, .nonactivatingPanel],
      backing: .buffered,
      defer: false
    )
    p.isOpaque = false
    p.backgroundColor = .clear
    p.appearance = NSAppearance(named: .darkAqua)
    p.hasShadow = false
    p.ignoresMouseEvents = true
    p.level = NSWindow.Level(rawValue: NSWindow.Level.statusBar.rawValue + 3)
    p.collectionBehavior = [.canJoinAllSpaces, .transient, .fullScreenAuxiliary, .ignoresCycle]

    let initContent = PianoHUDContent(
      icon: "sparkles",
      title: "Piano Monitor",
      subtitle: "Xiaomi Pad 8 Pro"
    )
    let h = NSHostingView(rootView: PianoGlassHUDView(content: initContent))
    h.sizingOptions = []
    h.frame = rect
    h.wantsLayer = true
    h.layer?.backgroundColor = NSColor.clear.cgColor
    p.contentView = h
    self.panel = p
    self.hosting = h
  }

  func show(_ content: PianoHUDContent) {
    ensurePanel()
    guard let panel, let hosting else { return }
    hideTimer?.invalidate()
    hideTimer = nil
    hosting.rootView = PianoGlassHUDView(content: content)

    let targetID = UInt32(PianoProMotionBridge.resolveBuiltinDisplayID())
    let scr = NSScreen.screens.first(where: {
      ($0.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber)?.uint32Value == targetID
    }) ?? NSScreen.main ?? NSScreen.screens.first

    if let scr {
      let vf = scr.visibleFrame
      panel.setFrameOrigin(NSPoint(x: round(vf.midX - panel.frame.width * 0.5), y: round(vf.minY + 36)))
    }
    panel.alphaValue = 0
    panel.orderFrontRegardless()
    NSAnimationContext.runAnimationGroup { ctx in
      ctx.duration = 0.16
      ctx.timingFunction = CAMediaTimingFunction(name: .easeOut)
      panel.animator().alphaValue = 1.0
    }
    hideTimer = Timer.scheduledTimer(withTimeInterval: 1.5, repeats: false) { [weak self] _ in
      Task { @MainActor [weak self] in
        guard let self, let panel = self.panel else { return }
        NSAnimationContext.runAnimationGroup({ ctx in
          ctx.duration = 0.26
          ctx.timingFunction = CAMediaTimingFunction(name: .easeIn)
          panel.animator().alphaValue = 0.0
        }, completionHandler: { [weak self] in
          Task { @MainActor [weak self] in
            if let p = self?.panel, p.alphaValue < 0.05 { p.orderOut(nil) }
          }
        })
      }
    }
  }
}

// MARK: - Observable Unified Control Center Store

@MainActor
final class PianoControlCenterStore: ObservableObject {
  @Published var touchMode: PianoTouchMode = .direct
  @Published var touchModeSeq: UInt32 = 0
  @Published var oskMode: PianoOskLayoutMode = .docked
  @Published var unlockStatus: PianoUnlockSnapshot = PianoUnlockSnapshot()
  @Published var refreshPreset: PianoRefreshPreset = .balanced120
  @Published var refreshPresets: [PianoRefreshPreset] = []   // the panel's rates at the current size: one button each
  @Published var measuredRefreshHz: Double = 120.0

  @Published var powerSettingsAvailable: Bool = false
  @Published var chargeLimitAvailable: Bool = false
  @Published var chargeLimitOn: Bool = false
  @Published var chargeLimitHeld: Bool = false
  @Published var autoDeepSleepOn: Bool = true
  @Published var autoBrightnessOn: Bool = true
  @Published var autoRotateOn: Bool = true
  @Published var smoothFirstOn: Bool = false

  @Published var torchAvailable: Bool = false
  @Published var torchLevelMa: Int32 = 0
  @Published var keepAwakeOn: Bool = false
  @Published var updateAvailableVersion: String? = nil   // offered by the home server (piano-update)
  @Published private(set) var updateAnswer: PianoUpdateAnswer = .idle
  private var updateAsked = false   // the check that runs was started here, so its end is said aloud
  var say: ((PianoHUDContent) -> Void)?   // host tests listen here instead of opening the capsule

  var onSetChargeLimit: ((Bool) -> Void)?
  var onSetAutoDeepSleep: ((Bool) -> Void)?
  var onSetAutoBrightness: ((Bool) -> Void)?
  var onSetTorchLevel: ((Int32) -> Void)?
  var onReplayOnboarding: (() -> Void)?
  var onCheckWirelessOTA: (() -> Void)?
  var onReportProblem: (() -> Void)?
  var onOpenTouchLock: ((String?) -> Void)?   // "pin" or "pattern": straight to its setup
  var onDismissPopover: (() -> Void)?
  var onStateMutated: (() -> Void)?

  let hud = PianoGlassHUDController()
  private var notifyTokens: [Int32] = []
  private nonisolated(unsafe) var distributedObservers: [NSObjectProtocol] = []
  private nonisolated(unsafe) var workspaceObserver: NSObjectProtocol?
  // Host tests put their own in: the real ones change the whole desktop.
  var readSmoothFirst: () -> Bool = PianoReduceTransparencyBridge.read
  var writeSmoothFirst: (Bool) -> Bool = PianoReduceTransparencyBridge.write
  var openSmoothFirstSettings: () -> Void = { PianoReduceTransparencyBridge.openSettings() }
  var writeOskMode: (PianoOskLayoutMode) -> Void = PianoOskModeBridge.write
  var lowerOsk: () -> Void = PianoOskModeBridge.lower
  var oskPreviewTime = Duration.seconds(2)
  private var oskPreview: Task<Void, Never>?
  private var keepAwakeAssertion: IOPMAssertionID = 0
  private var refreshCheck: Task<Void, Never>?

  init(registerNotifications: Bool = true) {
    refreshLocalControls()
    if registerNotifications {
      registerDarwinNotifications()
      registerDistributedNotifications()
      // System Settings, or the tile once WindowServer has taken it.
      workspaceObserver = NSWorkspace.shared.notificationCenter.addObserver(
        forName: NSWorkspace.accessibilityDisplayOptionsDidChangeNotification, object: nil, queue: .main
      ) { [weak self] _ in
        MainActor.assumeIsolated { self?.syncSmoothFirst() }
      }
    }
  }

  deinit {
    for tok in notifyTokens where tok != NOTIFY_TOKEN_INVALID {
      notify_cancel(tok)
    }
    for obs in distributedObservers {
      DistributedNotificationCenter.default().removeObserver(obs)
    }
    if let workspaceObserver { NSWorkspace.shared.notificationCenter.removeObserver(workspaceObserver) }
    if keepAwakeAssertion != 0 {
      IOPMAssertionRelease(keepAwakeAssertion)
    }
  }

  private func registerDarwinNotifications() {
    let names = [
      PianoTouchModeBridge.notifyName,
      PianoOskModeBridge.notifyName,
      PianoAutoRotateBridge.notifyName,
      PianoProMotionBridge.notifyName,
      PianoUnlockBridge.notifyName,
    ]
    for name in names {
      var tok: Int32 = NOTIFY_TOKEN_INVALID
      let st = notify_register_dispatch(name, &tok, DispatchQueue.main) { [weak self] _ in
        MainActor.assumeIsolated {
          self?.handleExternalNotification(name)
        }
      }
      if st == UInt32(NOTIFY_STATUS_OK), tok != NOTIFY_TOKEN_INVALID {
        notifyTokens.append(tok)
      }
    }
  }

  private func registerDistributedNotifications() {
    let dnc = DistributedNotificationCenter.default()
    let oskObs = dnc.addObserver(
      forName: Notification.Name(PianoOskModeBridge.notifyName),
      object: nil,
      queue: .main
    ) { [weak self] note in
      let parsed = PianoOskLayoutMode.fromUserInfo(note.userInfo)
      MainActor.assumeIsolated {
        guard let self else { return }
        let next = parsed ?? PianoOskModeBridge.read()
        if self.oskMode != next {
          self.oskMode = next
          self.onStateMutated?()
        }
      }
    }
    let touchObs = dnc.addObserver(
      forName: Notification.Name(PianoTouchModeBridge.notifyName),
      object: nil,
      queue: .main
    ) { [weak self] note in
      let modeStr = (note.userInfo?["mode"] as? String) ?? (note.userInfo?["modeName"] as? String)
      let parsed = PianoTouchMode.fromText(modeStr)
      MainActor.assumeIsolated {
        guard let self else { return }
        let next = parsed ?? PianoTouchModeBridge.read()
        if self.touchMode != next {
          self.touchMode = next
          self.touchModeSeq &+= 1
          self.onStateMutated?()
        }
      }
    }
    distributedObservers = [oskObs, touchObs]
  }

  private func handleExternalNotification(_ name: String) {
    switch name {
    case PianoTouchModeBridge.notifyName:
      let next = PianoTouchModeBridge.read()
      if next != touchMode {
        touchMode = next
        touchModeSeq &+= 1
      }
    case PianoOskModeBridge.notifyName:
      oskMode = PianoOskModeBridge.read()
    case PianoAutoRotateBridge.notifyName:
      autoRotateOn = PianoAutoRotateBridge.readEnabled()
    case PianoProMotionBridge.notifyName:
      syncRefreshRate(fallbackLiveHz: measuredRefreshHz)
    case PianoUnlockBridge.notifyName:
      refreshUnlockStatusAsync()
    default:
      break
    }
    onStateMutated?()
  }

  func refreshLocalControls() {
    touchMode = PianoTouchModeBridge.read()
    oskMode = PianoOskModeBridge.read()
    autoRotateOn = PianoAutoRotateBridge.readEnabled()
    syncSmoothFirst()
    syncRefreshRate(fallbackLiveHz: measuredRefreshHz)
    refreshUnlockStatusAsync()
  }

  func syncSmoothFirst() {
    let next = readSmoothFirst()
    if smoothFirstOn != next { smoothFirstOn = next }
  }

  func refreshUnlockStatusAsync() {
    Task.detached(priority: .utility) {
      let snap = PianoUnlockBridge.probe()
      await MainActor.run { [weak self] in
        if self?.unlockStatus != snap {
          self?.unlockStatus = snap
        }
      }
    }
  }

  func syncRefreshRate(fallbackLiveHz: Double) {
    let hz = PianoProMotionBridge.readCurrentRefreshHz(fallbackLiveHz: fallbackLiveHz)
    measuredRefreshHz = hz
    refreshPreset = PianoProMotionCore.nearestPreset(forRefreshHz: hz)
    let rates = PianoProMotionBridge.availablePresets()
    if refreshPresets != rates { refreshPresets = rates }
  }

  func syncFromLiveState(_ ls: PianoLiveState) {
    powerSettingsAvailable = ls.powerSettingsAvailable
    chargeLimitAvailable = ls.chargeLimitAvailable
    chargeLimitOn = ls.chargeLimitOn
    chargeLimitHeld = ls.chargeLimitHeld
    autoDeepSleepOn = ls.autoDeepSleepOn
    autoBrightnessOn = ls.autoBrightnessOn
    torchAvailable = ls.torchAvailable
    torchLevelMa = ls.torchLevelMa
    updateAvailableVersion = ls.updateAvailableText
    if ls.displayRefreshValid, ls.displayRefreshHz >= 30.0 {
      measuredRefreshHz = ls.displayRefreshHz
      refreshPreset = PianoProMotionCore.nearestPreset(forRefreshHz: ls.displayRefreshHz)
    }
  }

  // MARK: - User Actions

  func toggleTouchMode(showHUD: Bool = true) {
    selectTouchMode(touchMode.toggled, showHUD: showHUD)
  }

  func selectTouchMode(_ mode: PianoTouchMode, showHUD: Bool = true) {
    withAnimation(.spring(response: 0.28, dampingFraction: 0.80)) {
      touchMode = mode
      touchModeSeq &+= 1
    }
    PianoTouchModeBridge.write(mode)
    if showHUD {
      hud.show(PianoHUDContent(
        icon: mode.symbolName,
        title: mode.title,
        subtitle: mode.subtitle
      ))
    }
    onStateMutated?()
  }

  func selectOskMode(_ mode: PianoOskLayoutMode) {
    withAnimation(.spring(response: 0.28, dampingFraction: 0.80)) {
      oskMode = mode
    }
    writeOskMode(mode)
    onStateMutated?()
    // Choosing a layout raises the keyboard, which then covers the panel's lower half: show it for a moment, then lower it.
    oskPreview?.cancel()
    oskPreview = Task { [weak self] in
      guard let time = self?.oskPreviewTime else { return }
      try? await Task.sleep(for: time)
      guard let self, !Task.isCancelled else { return }
      self.lowerOsk()
    }
  }

  func openTouchUnlockSettings(preferredMode: String? = nil) {
    onDismissPopover?()
    onOpenTouchLock?(preferredMode)
  }

  func selectRefreshPreset(_ preset: PianoRefreshPreset, showHUD: Bool = true) {
    guard PianoProMotionBridge.applyPreset(preset) else {   // no such mode at this size, or macOS refused: show the rate in force
      refreshPresetRefused(preset)
      return
    }
    withAnimation(.spring(response: 0.28, dampingFraction: 0.80)) { refreshPreset = preset }
    onStateMutated?()
    // The driver changes the panel within a few frames of macOS's answer and then says what it measured, or that the old rate stayed.
    refreshCheck?.cancel()
    refreshCheck = Task { [weak self] in
      try? await Task.sleep(nanoseconds: 600_000_000)
      guard let self, !Task.isCancelled else { return }
      if PianoProMotionBridge.panelRefused(preset) {
        self.refreshPresetRefused(preset)
        return
      }
      self.syncRefreshRate(fallbackLiveHz: 0)
      if showHUD {
        self.hud.show(PianoHUDContent(icon: preset.symbolName, title: preset.fullTitle, subtitle: preset.subtitle))
      }
      self.onStateMutated?()
    }
  }

  private func refreshPresetRefused(_ preset: PianoRefreshPreset) {
    syncRefreshRate(fallbackLiveHz: 0)
    PianoProMotionBridge.persistPresetChoice(refreshPreset)   // the rate in force is the one to come back to
    hud.show(PianoHUDContent(
      icon: "exclamationmark.triangle.fill",
      title: PianoL10n.s(en: "\(preset.rawValue) Hz not available", zh: "无法切换到 \(preset.rawValue)Hz"),
      subtitle: PianoL10n.s(en: "The display keeps its current rate", zh: "屏幕保持当前刷新率")
    ))
    onStateMutated?()
  }

  func toggleChargeLimit() {
    guard chargeLimitAvailable else { return }
    let next = !chargeLimitOn
    chargeLimitOn = next
    onSetChargeLimit?(next)
  }

  func toggleAutoDeepSleep() {
    guard powerSettingsAvailable else { return }
    let next = !autoDeepSleepOn
    autoDeepSleepOn = next
    onSetAutoDeepSleep?(next)
  }

  func toggleAutoBrightness() {
    guard powerSettingsAvailable else { return }
    let next = !autoBrightnessOn
    autoBrightnessOn = next
    onSetAutoBrightness?(next)
  }

  func toggleAutoRotate() {
    let next = !autoRotateOn
    autoRotateOn = next
    PianoAutoRotateBridge.setEnabled(next)
    onStateMutated?()
  }

  // Smoothness First: one tap turns macOS's Reduce Transparency on or off. The tile shows what macOS says a second later, so a
  // setting that did not take falls back.
  func toggleSmoothFirst() {
    let next = !smoothFirstOn
    guard writeSmoothFirst(next) else {
      onDismissPopover?()
      openSmoothFirstSettings()
      return
    }
    smoothFirstOn = next
    onStateMutated?()
    Task { @MainActor [weak self] in
      try? await Task.sleep(for: .seconds(1))
      self?.syncSmoothFirst()
    }
  }

  func cycleTorch() {
    guard torchAvailable else { return }
    let next: Int32
    if torchLevelMa <= 0 { next = 100 }
    else if torchLevelMa < 200 { next = 200 }
    else if torchLevelMa < 400 { next = 400 }
    else { next = 0 }
    setTorchLevel(next)
  }

  func setTorchLevel(_ ma: Int32) {
    torchLevelMa = ma
    onSetTorchLevel?(ma)
  }

  func toggleKeepAwake() {
    if keepAwakeAssertion != 0 {
      IOPMAssertionRelease(keepAwakeAssertion)
      keepAwakeAssertion = 0
      keepAwakeOn = false
    } else {
      var id: IOPMAssertionID = 0
      let rc = IOPMAssertionCreateWithName(
        kIOPMAssertPreventUserIdleDisplaySleep as CFString,
        IOPMAssertionLevel(kIOPMAssertionLevelOn),
        "PianoMonitor Keep Awake" as CFString,
        &id
      )
      if rc == kIOReturnSuccess {
        keepAwakeAssertion = id
        keepAwakeOn = true
      }
    }
    onStateMutated?()
  }

  func replayOnboarding() {
    onDismissPopover?()
    onReplayOnboarding?()
  }

  func reportProblem() {
    onDismissPopover?()
    onReportProblem?()
  }

  func triggerWirelessOTA() {
    if updateAvailableVersion == nil {
      if case .available = updateAnswer {} else { updateAsked = true }
    }
    onCheckWirelessOTA?()
  }

  /// GitHub's checker says where it is, from the button, the gear menu or the daily check.
  func showUpdateAnswer(_ answer: PianoUpdateAnswer) {
    updateAnswer = answer
    guard updateAsked, let spoken = answer.spoken else { return }
    updateAsked = false
    let content = PianoHUDContent(icon: answer.symbolName, title: spoken.title, subtitle: spoken.subtitle)
    if let say { say(content) } else { hud.show(content) }
  }
}

// MARK: - Unified macOS 27 Liquid Glass Quick-Control Grid View (336 pt Popover Header)

struct PianoLiquidGlassControlCenterView: View {
  @ObservedObject var store: PianoControlCenterStore
  @Namespace private var oskNS
  @Namespace private var rateNS

  var body: some View {
    Group {
      if #available(macOS 26.0, *) {
        GlassEffectContainer(spacing: 8) {
          gridContent
        }
      } else {
        gridContent
      }
    }
    .frame(width: CGFloat(kInnerWidth))
    .fixedSize(horizontal: true, vertical: true)
  }

  private var gridContent: some View {
    VStack(spacing: 7) {
      // Row 1: Touch Mode (Direct <-> Trackpad) + Touch Lock Screen (piano-unlock)
      HStack(spacing: 8) {
        featureTile(
          identifier: "tile.touchMode",
          active: store.touchMode == .trackpad,
          enabled: true,
          accent: kPianoBlue,
          symbol: store.touchMode.symbolName,
          title: PianoL10n.s(en: "Touch Mode", zh: "触控模式"),
          subtitle: store.touchMode.title
        ) {
          store.toggleTouchMode()
        }

        featureTile(
          identifier: "tile.touchLock",
          active: store.unlockStatus.isActive,
          enabled: true,
          accent: Color(red: 0.20, green: 0.78, blue: 0.44),
          symbol: store.unlockStatus.isActive ? "lock.shield.fill" : "lock.open.display",
          title: PianoL10n.s(en: "Touch Lock", zh: "触控锁屏"),
          subtitle: store.unlockStatus.subtitle
        ) {
          store.openTouchUnlockSettings()
        }
      }

      // Row 2: On-Screen Keyboard Layout (Docked / Split Thumb / Floating Mini)
      oskModeCard

      // Row 3: ProMotion Refresh Rate Presets (60Hz / 120Hz / 144Hz)
      proMotionCard

      // Row 4: 2x3 Hardware & Power Quick-Toggle Grid
      LazyVGrid(
        columns: [
          GridItem(.flexible(minimum: 150), spacing: 8),
          GridItem(.flexible(minimum: 150), spacing: 8),
        ],
        spacing: 7
      ) {
        // 80% Charge Limit
        featureTile(
          identifier: "tile.chargeLimit",
          active: store.chargeLimitAvailable && store.chargeLimitOn,
          enabled: store.chargeLimitAvailable,
          accent: .green,
          symbol: "shield.checkered",
          title: PianoL10n.s(en: "80% Battery Guard", zh: "80% 电池保护"),
          subtitle: !store.chargeLimitAvailable
            ? PianoL10n.s(en: "Unavailable", zh: "暂不可用")
            : (store.chargeLimitOn
                ? (store.chargeLimitHeld
                    ? PianoL10n.s(en: "Bypass Active", zh: "旁路供电中")
                    : PianoL10n.s(en: "Hold at 80%", zh: "达标停充旁路"))
                : PianoL10n.s(en: "Charge to 100%", zh: "充至 100%"))
        ) {
          store.toggleChargeLimit()
        }

        // Screen-Off Auto Deep Sleep (piano-sleepd)
        featureTile(
          identifier: "tile.deepSleep",
          active: store.autoDeepSleepOn,
          enabled: store.powerSettingsAvailable,
          accent: Color(red: 0.42, green: 0.46, blue: 0.96),
          symbol: store.autoDeepSleepOn ? "moon.stars.fill" : "moon.zzz",
          title: PianoL10n.s(en: "Auto Deep Sleep", zh: "灭屏自动深睡"),
          subtitle: store.autoDeepSleepOn
            ? PianoL10n.s(en: "15s on Battery", zh: "电池熄屏 15s 休眠")
            : PianoL10n.s(en: "Stay Awake", zh: "已关闭")
        ) {
          store.toggleAutoDeepSleep()
        }

        // Automatic Brightness
        featureTile(
          identifier: "tile.autoBrightness",
          active: store.autoBrightnessOn,
          enabled: store.powerSettingsAvailable,
          accent: .orange,
          symbol: store.autoBrightnessOn ? "sun.max.fill" : "sun.min",
          title: PianoL10n.s(en: "Auto Brightness", zh: "自动亮度"),
          subtitle: store.autoBrightnessOn
            ? PianoL10n.s(en: "Ambient Sensor", zh: "环境光自适应")
            : PianoL10n.s(en: "Manual Slider", zh: "手动固定")
        ) {
          store.toggleAutoBrightness()
        }

        // Auto-Rotate
        featureTile(
          identifier: "tile.autoRotate",
          active: store.autoRotateOn,
          enabled: true,
          accent: kPianoBlue,
          symbol: store.autoRotateOn ? "rotate.right" : "lock.rotation",
          title: PianoL10n.s(en: "Auto-Rotate", zh: "自动旋转"),
          subtitle: store.autoRotateOn
            ? PianoL10n.s(en: "Gravity Active", zh: "随重力旋转")
            : PianoL10n.s(en: "Locked", zh: "方向已锁定")
        ) {
          store.toggleAutoRotate()
        }

        // Flashlight (PianoTorch)
        featureTile(
          identifier: "tile.torch",
          active: store.torchAvailable && store.torchLevelMa > 0,
          enabled: store.torchAvailable,
          accent: .yellow,
          symbol: (store.torchAvailable && store.torchLevelMa > 0) ? "flashlight.on.fill" : "flashlight.off.fill",
          title: PianoL10n.s(en: "Flashlight", zh: "手电筒"),
          subtitle: torchSubtitle
        ) {
          store.cycleTorch()
        }

        // Keep Awake
        featureTile(
          identifier: "tile.keepAwake",
          active: store.keepAwakeOn,
          enabled: true,
          accent: .cyan,
          symbol: store.keepAwakeOn ? "cup.and.saucer.fill" : "cup.and.saucer",
          title: PianoL10n.s(en: "Keep Awake", zh: "保持唤醒"),
          subtitle: store.keepAwakeOn
            ? PianoL10n.s(en: "Display Held On", zh: "已阻止熄屏")
            : PianoL10n.s(en: "Off", zh: "已关闭")
        ) {
          store.toggleKeepAwake()
        }
      }

      // Smoothness First: the whole row, so its long name fits
      featureTile(
        identifier: "tile.smoothFirst",
        active: store.smoothFirstOn,
        enabled: true,
        accent: Color(red: 0.10, green: 0.70, blue: 0.72),
        symbol: store.smoothFirstOn ? "wind" : "square.on.square.dashed",
        title: PianoL10n.s(en: "Smoothness First (Reduce Transparency)", zh: "流畅优先（减弱透明模糊）"),
        subtitle: store.smoothFirstOn
          ? PianoL10n.s(en: "Blur off · less GPU work for the desktop", zh: "已关闭毛玻璃 · 降低桌面合成负载")
          : PianoL10n.s(en: "Tap when a heavy app runs hot", zh: "重度应用发热时一键开启")
      ) {
        store.toggleSmoothFirst()
      }

      // Conditional 3-step torch bar when flashlight is ON
      if store.torchAvailable && store.torchLevelMa > 0 {
        torchStepStrip
      }

      // Compact Quick-Action Pill Rows: One-Click Wireless OTA Check + Replay Welcome Guide, then Report a Problem
      quickUtilityStrip
      reportProblemPill
    }
  }

  private var torchSubtitle: String {
    guard store.torchAvailable else {
      return PianoL10n.s(en: "Unavailable", zh: "暂不可用")
    }
    if store.torchLevelMa <= 0 { return PianoL10n.s(en: "Off", zh: "已关闭") }
    if store.torchLevelMa < 200 { return PianoL10n.s(en: "Low · Step 1", zh: "弱光 · 1档") }
    if store.torchLevelMa < 400 { return PianoL10n.s(en: "Med · Step 2", zh: "中光 · 2档") }
    return PianoL10n.s(en: "High · Step 3", zh: "强光 · 3档")
  }

  private func featureTile(
    identifier: String,
    active: Bool,
    enabled: Bool,
    accent: Color,
    symbol: String,
    title: String,
    subtitle: String,
    action: @escaping () -> Void
  ) -> some View {
    Button(action: action) {
      HStack(spacing: 9) {
        ZStack {
          Circle()
            .fill(active ? accent : Color.primary.opacity(0.10))
            .frame(width: 29, height: 29)
          Image(systemName: symbol)
            .font(.system(size: 13, weight: .semibold))
            .foregroundStyle(active ? .white : .primary.opacity(enabled ? 0.85 : 0.40))
        }
        VStack(alignment: .leading, spacing: 1.5) {
          Text(title)
            .font(.system(size: 11.5, weight: .semibold))
            .foregroundStyle(.primary.opacity(enabled ? 1.0 : 0.45))
            .lineLimit(1)
          Text(subtitle)
            .font(.system(size: 9.8, weight: .regular))
            .foregroundStyle(.secondary.opacity(enabled ? 0.95 : 0.45))
            .lineLimit(1)
        }
        Spacer(minLength: 0)
      }
      .padding(.horizontal, 10)
      .frame(maxWidth: .infinity, minHeight: 46, maxHeight: 46)
      .contentShape(RoundedRectangle(cornerRadius: 13, style: .continuous))
    }
    .buttonStyle(PianoTouchSpringButtonStyle(pressedScale: 0.97))
    .disabled(!enabled)
    .accessibilityIdentifier(identifier)
    .pianoLiquidGlassCard(
      cornerRadius: 13,
      activeTint: active ? accent.opacity(0.16) : nil
    )
  }

  private var oskModeCard: some View {
    VStack(spacing: 6) {
      HStack(spacing: 6) {
        Image(systemName: "keyboard.fill")
          .font(.system(size: 11, weight: .semibold))
          .foregroundStyle(kPianoBlue)
        Text(PianoL10n.s(en: "On-Screen Keyboard", zh: "屏幕键盘"))
          .font(.system(size: 11, weight: .semibold))
          .foregroundStyle(.primary)
        Spacer()
        Text(store.oskMode.shortTitle)
          .font(.system(size: 10, weight: .medium))
          .foregroundStyle(.secondary)
      }
      HStack(spacing: 5) {
        ForEach(PianoOskLayoutMode.allCases) { m in
          let sel = store.oskMode == m
          Button {
            store.selectOskMode(m)
          } label: {
            HStack(spacing: 4) {
              Image(systemName: m.symbolName)
                .font(.system(size: 10.5, weight: .semibold))
              Text(m.shortTitle)
                .font(.system(size: 10.5, weight: .semibold))
                .lineLimit(1)
            }
            .foregroundStyle(sel ? .white : .primary.opacity(0.85))
            .frame(maxWidth: .infinity, minHeight: 26, maxHeight: 26)
            .background {
              if sel {
                Capsule()
                  .fill(kPianoBlue)
                  .matchedGeometryEffect(id: "oskModeSeg", in: oskNS)
              } else {
                Capsule()
                  .fill(Color.primary.opacity(0.06))
              }
            }
          }
          .buttonStyle(.plain)
          .accessibilityIdentifier("osk.\(m.rawValue)")
        }
      }
    }
    .padding(.horizontal, 11)
    .padding(.vertical, 8)
    .pianoLiquidGlassCard(cornerRadius: 13)
  }

  private var proMotionCard: some View {
    VStack(spacing: 6) {
      HStack(spacing: 6) {
        Image(systemName: "gauge.with.dots.needle.67percent")
          .font(.system(size: 11, weight: .semibold))
          .foregroundStyle(Color(red: 0.36, green: 0.44, blue: 0.98))
        Text(PianoL10n.s(en: "ProMotion Refresh", zh: "刷新率档位 (ProMotion)"))
          .font(.system(size: 11, weight: .semibold))
          .foregroundStyle(.primary)
        Spacer()
        Text(String(format: "%.0f Hz", store.measuredRefreshHz))
          .font(.system(size: 10, weight: .bold, design: .rounded).monospacedDigit())
          .foregroundStyle(kPianoBlue)
          .padding(.horizontal, 6)
          .padding(.vertical, 1.5)
          .background(kPianoBlue.opacity(0.14), in: Capsule())
      }
      HStack(spacing: 5) {
        ForEach(store.refreshPresets) { p in
          let sel = store.refreshPreset == p
          Button {
            store.selectRefreshPreset(p)
          } label: {
            HStack(spacing: 3.5) {
              Image(systemName: p.symbolName)
                .font(.system(size: 10, weight: .semibold))
              Text(p.shortTitle)
                .font(.system(size: 10.5, weight: .semibold))
                .lineLimit(1)
                .minimumScaleFactor(0.7)
            }
            .foregroundStyle(sel ? .white : .primary.opacity(0.85))
            .frame(maxWidth: .infinity, minHeight: 26, maxHeight: 26)
            .background {
              if sel {
                Capsule()
                  .fill(LinearGradient(
                    colors: [kPianoBlue, Color(red: 0.36, green: 0.42, blue: 0.96)],
                    startPoint: .leading,
                    endPoint: .trailing
                  ))
                  .matchedGeometryEffect(id: "proMotionSeg", in: rateNS)
              } else {
                Capsule()
                  .fill(Color.primary.opacity(0.06))
              }
            }
          }
          .buttonStyle(.plain)
          .accessibilityIdentifier("rate.\(p.rawValue)")
        }
      }
    }
    .padding(.horizontal, 11)
    .padding(.vertical, 8)
    .pianoLiquidGlassCard(cornerRadius: 13)
  }

  private var torchStepStrip: some View {
    let steps: [(ma: Int32, label: String)] = [
      (100, PianoL10n.s(en: "Low", zh: "弱光")),
      (200, PianoL10n.s(en: "Medium", zh: "中光")),
      (400, PianoL10n.s(en: "High", zh: "强光")),
    ]
    return HStack(spacing: 6) {
      ForEach(steps, id: \.ma) { item in
        let sel = (item.ma == 100 && store.torchLevelMa > 0 && store.torchLevelMa < 200) ||
                  (item.ma == 200 && store.torchLevelMa >= 200 && store.torchLevelMa < 400) ||
                  (item.ma == 400 && store.torchLevelMa >= 400)
        Button {
          store.setTorchLevel(item.ma)
        } label: {
          Text(item.label)
            .font(.system(size: 10.5, weight: .semibold))
            .foregroundStyle(sel ? .black : .primary)
            .frame(maxWidth: .infinity, minHeight: 24, maxHeight: 24)
            .background(sel ? Color.yellow : Color.primary.opacity(0.08), in: Capsule())
        }
        .buttonStyle(.plain)
        .accessibilityIdentifier("torch.\(item.ma)")
      }
    }
  }

  private var reportProblemPill: some View {
    Button {
      store.reportProblem()
    } label: {
      HStack(spacing: 5) {
        Image(systemName: "exclamationmark.bubble.fill")
          .font(.system(size: 11, weight: .semibold))
          .foregroundStyle(.orange)
        Text(PianoL10n.s(en: "Report a Problem", zh: "问题反馈"))
          .font(.system(size: 10.8, weight: .semibold))
          .lineLimit(1)
      }
      .frame(maxWidth: .infinity, minHeight: 28, maxHeight: 28)
    }
    .buttonStyle(PianoTouchSpringButtonStyle(pressedScale: 0.97))
    .accessibilityIdentifier("panel.report")
    .pianoLiquidGlassCard(cornerRadius: 10)
  }

  private var updateColor: Color {
    if store.updateAvailableVersion != nil { return .green }
    switch store.updateAnswer {
    case .available, .upToDate: return .green
    case .failed: return .orange
    case .idle, .checking: return kPianoBlue
    }
  }

  private var quickUtilityStrip: some View {
    HStack(spacing: 8) {
      Button {
        store.triggerWirelessOTA()
      } label: {
        HStack(spacing: 5) {
          Image(systemName: store.updateAvailableVersion != nil ? "arrow.down.circle.fill" : store.updateAnswer.symbolName)
            .font(.system(size: 11, weight: .semibold))
            .foregroundStyle(updateColor)
          Text(store.updateAvailableVersion != nil
               ? PianoL10n.s(en: "Wireless OTA Ready", zh: "一键无线升级")
               : store.updateAnswer.buttonTitle)
            .font(.system(size: 10.8, weight: .semibold))
            .lineLimit(1)
        }
        .frame(maxWidth: .infinity, minHeight: 28, maxHeight: 28)
      }
      .buttonStyle(PianoTouchSpringButtonStyle(pressedScale: 0.97))
      .accessibilityIdentifier("panel.update")
      .pianoLiquidGlassCard(cornerRadius: 10)

      Button {
        store.replayOnboarding()
      } label: {
        HStack(spacing: 5) {
          Image(systemName: "hand.wave.fill")
            .font(.system(size: 11, weight: .semibold))
            .foregroundStyle(Color(red: 0.44, green: 0.46, blue: 0.96))
          Text(PianoL10n.s(en: "Replay Welcome Guide", zh: "重播新手引导"))
            .font(.system(size: 10.8, weight: .semibold))
            .lineLimit(1)
        }
        .frame(maxWidth: .infinity, minHeight: 28, maxHeight: 28)
      }
      .buttonStyle(PianoTouchSpringButtonStyle(pressedScale: 0.97))
      .accessibilityIdentifier("panel.guide")
      .pianoLiquidGlassCard(cornerRadius: 10)
    }
  }
}
