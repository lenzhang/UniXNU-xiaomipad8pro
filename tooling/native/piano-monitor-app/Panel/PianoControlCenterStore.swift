// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// Copyright (c) 2026, Leo Zhang. All rights reserved.
//
// The capsule at the bottom of the screen and the state behind the panel, the settings window and the welcome guide
// (Xiaomi Pad 8 Pro, piano / SM8750). Adapted from GuangYiDing/OPPO-Pad-Mini-macOS-Release
// tools/tablet/OPDTouchControl/OPDLiquidGlassUI.swift (BSD-2-Clause-Patent).

import AppKit
import Combine
import CoreGraphics
import Darwin
import Foundation
import SwiftUI

private let kPianoBlue = Color(red: 0.06, green: 0.52, blue: 1.0)

extension View {
  @ViewBuilder
  func pianoLiquidGlassCapsule(tint: Color) -> some View {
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

struct PianoGlassHUDView: View {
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
    .frame(minWidth: 308)
    .frame(height: 62)
    .fixedSize()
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
    p.level = NSWindow.Level(rawValue: Int(CGWindowLevelForKey(.assistiveTechHighWindow)) + 1)   // the on-screen keyboard has that one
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

  /// The capsule with CONTENT in its place, as wide as its words. Not on the screen yet.
  func prepare(_ content: PianoHUDContent) -> NSPanel? {
    ensurePanel()
    guard let panel, let hosting else { return nil }
    let view = PianoGlassHUDView(content: content)
    hosting.rootView = view
    panel.setContentSize(NSHostingView(rootView: view).fittingSize)   // the panel's own view has no sizing of its own: it says 0

    let targetID = UInt32(PianoProMotionBridge.resolveBuiltinDisplayID())
    let scr = NSScreen.screens.first(where: {
      ($0.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber)?.uint32Value == targetID
    }) ?? NSScreen.main ?? NSScreen.screens.first

    if let scr {
      let vf = scr.visibleFrame
      panel.setFrameOrigin(NSPoint(x: round(vf.midX - panel.frame.width * 0.5), y: round(vf.minY + 36)))
    }
    return panel
  }

  func show(_ content: PianoHUDContent, seconds: TimeInterval = 1.5) {
    hideTimer?.invalidate()
    hideTimer = nil
    guard let panel = prepare(content) else { return }
    panel.alphaValue = 0
    panel.orderFrontRegardless()
    NSAnimationContext.runAnimationGroup { ctx in
      ctx.duration = 0.16
      ctx.timingFunction = CAMediaTimingFunction(name: .easeOut)
      panel.animator().alphaValue = 1.0
    }
    hideTimer = Timer.scheduledTimer(withTimeInterval: seconds, repeats: false) { [weak self] _ in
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

// MARK: - What the panel, the settings window and the guide show and do

/// The panel's content: the tiles, or the choices of one of them.
enum PianoPanelPage: Equatable { case tiles, keyboard, rate }

@MainActor
final class PianoControlCenterStore: ObservableObject {
  @Published var touchMode: PianoTouchMode = .direct
  @Published var touchModeSeq: UInt32 = 0
  @Published var oskMode: PianoOskLayoutMode = .docked
  @Published private(set) var oskByHand = false   // the keyboard's menu bar icon alone raises it
  @Published var unlockStatus: PianoUnlockSnapshot = PianoUnlockSnapshot()
  @Published var refreshPreset: PianoRefreshPreset = .balanced120
  @Published var refreshPresets: [PianoRefreshPreset] = []   // the panel's rates at the current size: one button each
  @Published var measuredRefreshHz: Double = 120.0
  @Published private(set) var rateLowered: PianoRateReason?       // refreshPreset is the choice, the panel runs at less
  @Published private(set) var refreshWish: PianoRefreshPreset?     // asked for, and not answered yet
  @Published private(set) var refreshProblem: String?              // why the last wish did not take
  @Published private(set) var touchProblem: String?
  @Published var panelPage = PianoPanelPage.tiles
  @Published var sayWayBack = false   // trackpad mode was switched on in this panel: say how to leave it, until the panel closes
  @Published var reading = PianoReading()
  @Published var panelRoom: CGFloat = 900   // points below the menu bar

  @Published var powerSettingsAvailable: Bool = false
  @Published var powerSettingsError: String?   // why the last change was refused
  @Published var chargeLimitAvailable: Bool = false
  @Published var chargeLimitOn: Bool = false
  @Published var autoDeepSleepOn: Bool = true
  @Published var autoBrightnessOn: Bool = true
  @Published var autoRotateOn: Bool = true
  @Published var smoothFirstOn: Bool = false
  @Published var islandOn: Bool?              // the choice for the next start; nil: piano-power-settings does not answer
  @Published var islandBusy = false           // the start menu is being written
  @Published var islandProblem: String?       // why the last choice was not kept
  @Published var islandShown = piano_island_shown()   // what this boot has

  @Published var torchAvailable: Bool = false
  @Published var torchLevelMa: Int32 = 0
  @Published var torchProblem: String?        // why the last press had no effect
  @Published var torchChoiceMa: Int32 = 100   // the level the light is switched on with
  @Published var keepAwakeOn: Bool = false
  @Published var lidSleepOnBattery: Bool = true
  @Published var powerKeyDisplayOff: Bool = true
  @Published var updateAvailableVersion: String? = nil   // offered by the home server (piano-update)
  @Published var updateFailure: String?                  // how the home server's last update ended, when it failed
  @Published private(set) var updateAnswer: PianoUpdateAnswer = .idle
  private var updateAsked = false   // the check that runs was started here, so its end is said aloud
  var say: ((PianoHUDContent) -> Void)?   // host tests listen here instead of opening the capsule

  var onSetChargeLimit: ((Bool) -> Void)?
  var onSetAutoDeepSleep: ((Bool) -> Void)?
  var onSetAutoBrightness: ((Bool) -> Void)?
  var onSetTorchLevel: ((Int32) -> Void)?
  var onSetLidSleep: ((Bool) -> Void)?
  var onSetPowerKeyDisplayOff: ((Bool) -> Void)?
  var onSetIsland: ((Bool) -> Void)?
  var onCheckWirelessOTA: (() -> Void)?
  var onOpenTouchLock: ((String?) -> Void)?   // "pin" or "pattern": straight to its setup
  var onOpenSettings: ((PianoSettingsSection?, String?) -> Void)?   // the page, nil: the one shown last; the group on it to show
  var onOpenFeedback: (() -> Void)?
  var keepAwake: (isOn: () -> Bool, toggle: () -> Void)?   // Controls.m's, which its own menu bar item drives too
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
  var readTouchMode: () -> PianoTouchMode = PianoTouchModeBridge.read
  var writeTouchMode: (PianoTouchMode) -> Void = PianoTouchModeBridge.write
  var readOskMode: () -> PianoOskLayoutMode = PianoOskModeBridge.read
  var writeOskMode: (PianoOskLayoutMode) -> Void = PianoOskModeBridge.write
  var readOskByHand: () -> Bool = PianoOskModeBridge.readByHand
  var writeOskByHand: (Bool) -> Void = PianoOskModeBridge.writeByHand
  var readAutoRotate: () -> Bool = PianoAutoRotateBridge.readEnabled
  var writeAutoRotate: (Bool) -> Void = PianoAutoRotateBridge.setEnabled
  var applyRate: (PianoRefreshPreset) -> Bool = PianoProMotionBridge.applyPreset
  var rateRefused: (PianoRefreshPreset) -> Bool = PianoProMotionBridge.panelRefused
  var readRate: (Double) -> Double = { PianoProMotionBridge.readCurrentRefreshHz(fallbackLiveHz: $0) }
  var readLowered: (Double) -> PianoLoweredRate? = PianoProMotionBridge.lowered
  var readRates: () -> [PianoRefreshPreset] = PianoProMotionBridge.availablePresets
  var answerTime = Duration.milliseconds(600)   // the driver and PianoTouch have answered by then
  static let torchChoiceKey = "TorchLevel"
  static let torchLevels: [Int32] = [100, 200, 400]
  var lowerOsk: () -> Void = PianoOskModeBridge.lower
  var oskPreviewTime = Duration.seconds(2)
  private var oskPreview: Task<Void, Never>?
  private var touchCheck: Task<Void, Never>?
  private var refreshCheck: Task<Void, Never>?

  init(registerNotifications: Bool = true) {
    let choice = Int32(clamping: UserDefaults.standard.integer(forKey: Self.torchChoiceKey))
    if Self.torchLevels.contains(choice) { torchChoiceMa = choice }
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
        let next = parsed ?? self.readOskMode()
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
    ) { [weak self] _ in   // the word in it can be our own wish: ask what is in force
      MainActor.assumeIsolated {
        guard let self else { return }
        self.readTouchModeAgain()
      }
    }
    distributedObservers = [oskObs, touchObs]
  }

  private func handleExternalNotification(_ name: String) {
    switch name {
    case PianoTouchModeBridge.notifyName:
      readTouchModeAgain()
      return
    case PianoOskModeBridge.notifyName:
      oskMode = readOskMode()
    case PianoAutoRotateBridge.notifyName:
      autoRotateOn = readAutoRotate()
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
    touchMode = readTouchMode()
    oskMode = readOskMode()
    oskByHand = readOskByHand()
    autoRotateOn = readAutoRotate()
    keepAwakeOn = keepAwake?.isOn() ?? false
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
    let hz = readRate(fallbackLiveHz)
    measuredRefreshHz = hz
    let lowered = readLowered(hz)
    if rateLowered != lowered?.reason { rateLowered = lowered?.reason }
    refreshPreset = lowered?.chosen ?? PianoProMotionCore.nearestPreset(forRefreshHz: hz)
    let rates = readRates()
    if refreshPresets != rates { refreshPresets = rates }
  }

  /// The panel opens: its first page, and nothing left over from the last time.
  func panelOpens() {
    panelPage = .tiles
    sayWayBack = false
    refreshProblem = nil
    touchProblem = nil
    torchProblem = nil
  }

  // MARK: - User Actions

  /// The tile and the row show what PianoTouch says, not the wish.
  func selectTouchMode(_ mode: PianoTouchMode) {
    writeTouchMode(mode)
    touchProblem = nil
    sayWayBack = false
    touchCheck?.cancel()
    guard !takeTouchMode(mode) else { return }
    touchCheck = Task { [weak self] in
      guard let time = self?.answerTime else { return }
      try? await Task.sleep(for: time)
      guard let self, !Task.isCancelled, !self.takeTouchMode(mode) else { return }
      self.touchProblem = PianoL10n.s(en: "The touch screen did not answer", zh: "触屏没有回应")
    }
  }

  /// Something may have changed the glass's mode: the driver says so after the four-finger double tap and after every write of its sysctl.
  @discardableResult func readTouchModeAgain() -> PianoTouchMode {
    let now = readTouchMode()
    guard now != touchMode else { return now }
    touchMode = now
    touchModeSeq &+= 1
    onStateMutated?()
    tell(PianoHUDContent(icon: now.symbolName, title: now.hint.title, subtitle: now.hint.subtitle), seconds: 2)
    return now
  }

  private func tell(_ content: PianoHUDContent, seconds: TimeInterval = 1.5) {
    if let say { say(content) } else { hud.show(content, seconds: seconds) }
  }

  private func takeTouchMode(_ wanted: PianoTouchMode) -> Bool {
    let now = readTouchModeAgain()
    sayWayBack = now == wanted && now == .trackpad
    return now == wanted
  }

  func selectOskMode(_ mode: PianoOskLayoutMode) {
    writeOskMode(mode)
    oskMode = readOskMode()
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

  func selectOskByHand(_ byHand: Bool) {
    writeOskByHand(byHand)
    oskByHand = readOskByHand()
  }

  func openTouchUnlockSettings(preferredMode: String? = nil) {
    onDismissPopover?()
    onOpenTouchLock?(preferredMode)
  }

  /// showHUD: a refusal is said in the capsule too, where no tile shows it (the guide).
  func selectRefreshPreset(_ preset: PianoRefreshPreset, showHUD: Bool = false) {
    if rateLowered != nil && preset == refreshPreset { return }   // chosen already: it comes back with the pen put away, another size or Low Power Mode off
    refreshCheck?.cancel()
    refreshProblem = nil
    guard applyRate(preset) else {   // no such mode at this size, or macOS refused: show the rate in force
      refreshPresetRefused(preset, showHUD)
      return
    }
    refreshWish = preset
    // The driver changes the panel within a few frames of macOS's answer and then says what it measured, or that the old rate stayed.
    refreshCheck = Task { [weak self] in
      guard let time = self?.answerTime else { return }
      try? await Task.sleep(for: time)
      guard let self, !Task.isCancelled else { return }
      if self.rateRefused(preset) {
        self.refreshPresetRefused(preset, showHUD)
        return
      }
      self.refreshWish = nil
      self.syncRefreshRate(fallbackLiveHz: 0)
      self.onStateMutated?()
    }
  }

  private func refreshPresetRefused(_ preset: PianoRefreshPreset, _ showHUD: Bool) {
    refreshWish = nil
    syncRefreshRate(fallbackLiveHz: 0)
    refreshProblem = PianoL10n.s(en: "\(preset.rawValue) Hz was refused", zh: "屏幕不接受 \(preset.rawValue) Hz")
    if showHUD {
      hud.show(PianoHUDContent(
        icon: "exclamationmark.triangle.fill",
        title: PianoL10n.s(en: "\(preset.rawValue) Hz not available", zh: "无法切换到 \(preset.rawValue)Hz"),
        subtitle: PianoL10n.s(en: "The display keeps its current rate", zh: "屏幕保持当前刷新率")
      ))
    }
    onStateMutated?()
  }

  func toggleChargeLimit() {
    guard chargeLimitAvailable else { return }
    onSetChargeLimit?(!chargeLimitOn)   // the answer of piano-power-settings sets it
  }

  func toggleAutoDeepSleep() {
    guard powerSettingsAvailable else { return }
    onSetAutoDeepSleep?(!autoDeepSleepOn)   // the answer of piano-power-settings sets it
  }

  func toggleAutoBrightness() {
    guard powerSettingsAvailable else { return }
    onSetAutoBrightness?(!autoBrightnessOn)   // the answer of piano-power-settings sets it
  }

  func toggleAutoRotate() {
    writeAutoRotate(!autoRotateOn)
    autoRotateOn = readAutoRotate()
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

  /// Also without the driver: the answer then says so.
  func toggleTorch() {
    onSetTorchLevel?(torchLevelMa > 0 ? 0 : torchChoiceMa)   // the driver's answer sets torchLevelMa
  }

  /// The level to switch on with; a light that is on follows at once.
  func chooseTorchLevel(_ ma: Int32) {
    torchChoiceMa = ma
    UserDefaults.standard.set(Int(ma), forKey: Self.torchChoiceKey)
    if torchLevelMa > 0 { onSetTorchLevel?(ma) }
  }

  func toggleKeepAwake() {
    keepAwake?.toggle()
    keepAwakeOn = keepAwake?.isOn() ?? false
    onStateMutated?()
  }

  func openSettings(_ section: PianoSettingsSection? = nil, at group: String? = nil) {
    onDismissPopover?()
    onOpenSettings?(section, group)
  }

  func openFeedback() {
    onDismissPopover?()
    onOpenFeedback?()
  }

  /// A new version, from GitHub or from the home server.
  var newVersion: String? {
    if case .available(let version) = updateAnswer { return "v" + version }
    return updateAvailableVersion
  }

  var updateButtonTitle: String {
    if case .available = updateAnswer { return updateAnswer.buttonTitle }
    return updateAvailableVersion.map { PianoL10n.s(en: "Upgrade to \($0)", zh: "升级到 \($0)") } ?? updateAnswer.buttonTitle
  }

  func triggerWirelessOTA() {
    if updateAvailableVersion == nil {
      if case .available = updateAnswer {} else { updateAsked = true }
    }
    onCheckWirelessOTA?()
  }

  /// GitHub's checker says where it is, from the button or the daily check.
  func showUpdateAnswer(_ answer: PianoUpdateAnswer) {
    updateAnswer = answer
    guard updateAsked, let spoken = answer.spoken else { return }
    updateAsked = false
    tell(PianoHUDContent(icon: answer.symbolName, title: spoken.title, subtitle: spoken.subtitle))
  }
}
