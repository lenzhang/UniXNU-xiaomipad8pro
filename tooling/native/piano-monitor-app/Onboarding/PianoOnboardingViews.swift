// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// Copyright (c) 2026, Leo Zhang. All rights reserved.
//
// Apple Setup Assistant-inspired 6-Screen Liquid Glass Touch Onboarding for Xiaomi Pad 8 Pro
// (piano, SM8750):
//   1. Welcome "hello / 你好"
//   2. The lock screen's pattern or PIN, set here (W-536)
//   3. Touch & Virtual Trackpad 4-finger switch
//   4. Floating / Split / Docked Keyboard & Spacebar cursor
//   5. 120/144Hz ProMotion & Battery 80% / Screen-Off Auto-Sleep
//   6. Dual-Boot & One-Click Wireless OTA
// Adapted from GuangYiDing/OPPO-Pad-Mini-macOS-Release tools/tablet/OPDTouchControl/Onboarding/.

import AppKit
import Combine
import CoreGraphics
import Darwin
import Foundation
import SwiftUI

// MARK: - Window Controller & Launch Guardrails

@MainActor
final class PianoOnboardingWindowController: NSObject, NSWindowDelegate {
  private let store: PianoControlCenterStore
  private let lock: PianoTouchLockModel
  private let navBox = NavBox()
  private var window: NSWindow?
  private var screenObserver: NSObjectProtocol?
  private var keyMonitor: Any?

  @MainActor
  final class NavBox: ObservableObject {
    @Published var navigator = PianoOnboardingNavigator()
  }

  var isVisible: Bool {
    window?.isVisible ?? false
  }

  init(store: PianoControlCenterStore, lock: PianoTouchLockModel) {
    self.store = store
    self.lock = lock
    super.init()
  }

  static func currentCompletedVersion(defaults: UserDefaults = .standard) -> Int {
    let udVer = defaults.integer(forKey: PianoOnboardingLaunchPolicy.completedVersionKey)
    let fileVer = PianoOnboardingSharedState.load(from: PianoOnboardingSharedState.defaultFileURL())?.completedVersion ?? 0
    return max(udVer, fileVer)
  }

  static func persistCompletion(defaults: UserDefaults = .standard) {
    let ver = PianoOnboardingLaunchPolicy.currentVersion
    defaults.set(ver, forKey: PianoOnboardingLaunchPolicy.completedVersionKey)
    let state = PianoOnboardingSharedState(
      completedVersion: ver,
      completedAtEpochSec: Int64(Date().timeIntervalSince1970)
    )
    try? PianoOnboardingSharedState.save(state, to: PianoOnboardingSharedState.defaultFileURL())
  }

  // No session dictionary, or one whose login is not done, is no desktop to show a window on.
  private static func sessionState() -> (onConsole: Bool, locked: Bool) {
    guard let session = CGSessionCopyCurrentDictionary() as? [String: Any] else { return (false, true) }
    let onConsole = (session[kCGSessionOnConsoleKey as String] as? Bool) ?? false
    let loginDone = (session[kCGSessionLoginDoneKey as String] as? Bool) ?? false
    return (onConsole && loginDone, (session["CGSSessionScreenIsLocked"] as? Bool) ?? false)
  }

  static func mayPresentNow() -> Bool {
    let (onConsole, locked) = sessionState()
    return PianoOnboardingLaunchPolicy.mayPresent(
      uid: getuid(), euid: geteuid(), username: NSUserName(), sessionOnConsole: onConsole, sessionScreenLocked: locked,
      environment: ProcessInfo.processInfo.environment)
  }

  static func shouldAutoPresentNow(defaults: UserDefaults = .standard) -> Bool {
    let (onConsole, locked) = sessionState()
    return PianoOnboardingLaunchPolicy.shouldAutoPresent(
      uid: getuid(),
      euid: geteuid(),
      username: NSUserName(),
      sessionOnConsole: onConsole,
      sessionScreenLocked: locked,
      environment: ProcessInfo.processInfo.environment,
      skipDefault: defaults.bool(forKey: PianoOnboardingLaunchPolicy.skipDefaultKey),
      automatedGuiTestRunning: PianoOnboardingLaunchPolicy.detectAutomatedGuiTest(),
      completedVersion: currentCompletedVersion(defaults: defaults)
    )
  }

  func presentIfNeededOnFirstLogin() {
    guard Self.shouldAutoPresentNow() else { return }
    // Persist immediately on first auto-present so reboots/relaunches never nag a second time.
    Self.persistCompletion()
    present(initialStep: .hello)
  }

  // Every way in comes through here: the first login, the menu's replay and --onboarding.
  func present(initialStep: PianoOnboardingStep? = nil) {
    guard Self.mayPresentNow() else { return }
    store.refreshLocalControls()
    navBox.navigator = PianoOnboardingNavigator(
      steps: PianoOnboardingStep.defaultSequence,
      initialStep: initialStep
    )

    if window == nil {
      createWindow()
    }
    guard let win = window else { return }

    repositionWindow(win, animated: false)
    win.alphaValue = 0.0
    win.pianoComeToFront()

    NSAnimationContext.runAnimationGroup { ctx in
      ctx.duration = 0.32
      ctx.timingFunction = CAMediaTimingFunction(name: .easeOut)
      win.animator().alphaValue = 1.0
    }
    installMonitors()
  }

  func dismiss(markCompleted: Bool = true, showWelcomeHUD: Bool = false) {
    removeMonitors()
    lock.leaveGuide()
    if markCompleted {
      Self.persistCompletion()
    }
    guard let win = window else { return }

    NSAnimationContext.runAnimationGroup({ ctx in
      ctx.duration = 0.22
      ctx.timingFunction = CAMediaTimingFunction(name: .easeIn)
      win.animator().alphaValue = 0.0
    }, completionHandler: { [weak self] in
      Task { @MainActor [weak self] in
        win.orderOut(nil)
        win.alphaValue = 1.0
        if showWelcomeHUD {
          self?.store.hud.show(PianoHUDContent(
            icon: "sparkles",
            title: PianoL10n.s(en: "Welcome to macOS 27.3", zh: "欢迎使用 macOS 27.3"),
            subtitle: PianoL10n.s(en: "Piano Monitor is ready in the top menu bar", zh: "Piano 控制中心已在顶部菜单栏就绪")
          ))
        }
      }
    })
  }

  private func createWindow() {
    let vf = (NSScreen.main ?? NSScreen.screens.first)?.visibleFrame
      ?? NSRect(x: 0, y: 0, width: 1280, height: 853)
    let rect = PianoOnboardingWindowGeometry.targetFrame(for: vf)

    let win = NSWindow(
      contentRect: rect,
      styleMask: [.titled, .closable, .fullSizeContentView],
      backing: .buffered,
      defer: false
    )
    win.title = "Xiaomi Pad 8 Pro"
    win.setAccessibilityIdentifier("guide.window")
    win.titleVisibility = .hidden
    win.titlebarAppearsTransparent = true
    win.isMovableByWindowBackground = false   // a pattern is drawn here
    win.isReleasedWhenClosed = false
    win.backgroundColor = .windowBackgroundColor
    win.isOpaque = true
    win.hasShadow = true
    win.minSize = NSSize(width: 520, height: 450)
    win.delegate = self

    let wrapper = WrapperView(
      store: store,
      lock: lock,
      navBox: navBox,
      onFinish: { [weak self] in
        self?.dismiss(markCompleted: true, showWelcomeHUD: true)
      }
    )
    win.contentViewController = NSHostingController(rootView: wrapper)
    win.setFrame(rect, display: false)
    window = win
  }

  private func repositionWindow(_ win: NSWindow, animated: Bool) {
    guard let scr = win.screen ?? NSScreen.main ?? NSScreen.screens.first else { return }
    let target = PianoOnboardingWindowGeometry.targetFrame(for: scr.visibleFrame)
    if animated {
      NSAnimationContext.runAnimationGroup { ctx in
        ctx.duration = 0.26
        ctx.timingFunction = CAMediaTimingFunction(name: .easeInEaseOut)
        win.animator().setFrame(target, display: true)
      }
    } else {
      win.setFrame(target, display: true)
    }
  }

  private func installMonitors() {
    removeMonitors()
    screenObserver = NotificationCenter.default.addObserver(
      forName: NSApplication.didChangeScreenParametersNotification,
      object: nil,
      queue: .main
    ) { [weak self] _ in
      Task { @MainActor [weak self] in
        guard let self, let win = self.window, win.isVisible else { return }
        self.repositionWindow(win, animated: true)
      }
    }
    keyMonitor = NSEvent.addLocalMonitorForEvents(matching: [.keyDown]) { [weak self] ev in
      guard let self, let win = self.window, win.isKeyWindow else { return ev }
      let step = self.navBox.navigator.currentStep   // a PIN is typed in the lock's step until it is set
      if (step == .keyboard || step == .unlock && !self.lock.isOn || win.firstResponder is NSTextView) && ev.keyCode != 53 {
        return ev
      }
      switch ev.keyCode {
      case 53: // Escape
        self.dismiss(markCompleted: true, showWelcomeHUD: false)
        return nil
      case 124, 36, 76: // Right Arrow / Return / Enter
        if self.navBox.navigator.currentStep == .bootOta {
          self.dismiss(markCompleted: true, showWelcomeHUD: true)
        } else {
          withAnimation(PianoOnboardingTheme.pageSpring) {
            _ = self.navBox.navigator.goNext()
          }
        }
        return nil
      case 123: // Left Arrow
        withAnimation(PianoOnboardingTheme.pageSpring) {
          _ = self.navBox.navigator.goBack()
        }
        return nil
      default:
        return ev
      }
    }
  }

  private func removeMonitors() {
    if let obs = screenObserver {
      NotificationCenter.default.removeObserver(obs)
      screenObserver = nil
    }
    if let m = keyMonitor {
      NSEvent.removeMonitor(m)
      keyMonitor = nil
    }
  }

  func windowWillClose(_ notification: Notification) {
    removeMonitors()
    lock.leaveGuide()
    Self.persistCompletion()
  }

  private struct WrapperView: View {
    @ObservedObject var store: PianoControlCenterStore
    let lock: PianoTouchLockModel
    @ObservedObject var navBox: NavBox
    let onFinish: () -> Void

    var body: some View {
      PianoOnboardingRootView(
        store: store,
        lock: lock,
        navigator: $navBox.navigator,
        onFinish: onFinish
      )
    }
  }
}

// MARK: - Root Container View

struct PianoOnboardingRootView: View {
  @ObservedObject var store: PianoControlCenterStore
  let lock: PianoTouchLockModel
  @Binding var navigator: PianoOnboardingNavigator
  let onFinish: () -> Void

  @State private var transientHud: (title: String, sub: String, symbol: String)? = nil
  @State private var hudDismissTask: Task<Void, Never>? = nil

  private var step: PianoOnboardingStep { navigator.currentStep }

  var body: some View {
    ZStack {
      PianoOnboardingAuroraBackdrop(step: step)
        .ignoresSafeArea(.all)

      VStack(spacing: 0) {
        topBar
          .frame(height: 36)

        ZStack {
          stepView(for: step)
            .id(step)
            .transition(.pianoOnboardingSlide(direction: navigator.lastDirection))
        }
        .frame(maxWidth: .infinity, maxHeight: .infinity)
        .padding(.horizontal, 28)

        if step != .hello {
          bottomBar
            .transition(.move(edge: .bottom).combined(with: .opacity))
        }
      }

      if let hud = transientHud {
        VStack {
          PianoMiniFluidCloudPill(title: hud.title, subtitle: hud.sub, symbol: hud.symbol)
            .padding(.top, 14)
          Spacer()
        }
        .transition(.move(edge: .top).combined(with: .scale(scale: 0.9)).combined(with: .opacity))
        .zIndex(50)
        .allowsHitTesting(false)
      }
    }
    .animation(PianoOnboardingTheme.pageSpring, value: step)
    .onChange(of: step, initial: true) { _, newStep in
      if newStep == .unlock { Task { await lock.openGuide() } } else { lock.leaveGuide() }
    }
    .onDisappear {
      hudDismissTask?.cancel()
    }
  }

  private func showFeedback(title: String, sub: String, symbol: String) {
    hudDismissTask?.cancel()
    withAnimation(PianoOnboardingTheme.bouncySpring) {
      transientHud = (title, sub, symbol)
    }
    hudDismissTask = Task {
      try? await Task.sleep(nanoseconds: 2_100_000_000)
      guard !Task.isCancelled else { return }
      await MainActor.run {
        withAnimation(.easeOut(duration: 0.24)) {
          transientHud = nil
        }
      }
    }
  }

  @ViewBuilder
  private var topBar: some View {
    HStack {
      Spacer()
      if step == .bootOta {
        PianoMenuBarBeaconPill()
          .padding(.trailing, 18)
          .padding(.top, 8)
          .transition(.scale(scale: 0.85).combined(with: .opacity))
      }
    }
  }

  @ViewBuilder
  private func stepView(for s: PianoOnboardingStep) -> some View {
    switch s {
    case .hello:
      PianoHelloStepView {
        withAnimation(PianoOnboardingTheme.pageSpring) {
          _ = navigator.goNext()
        }
      }
    case .touch:
      PianoTouchStepView(store: store) { mode in
        showFeedback(title: mode.title, sub: mode.subtitle, symbol: mode.symbolName)
      }
    case .keyboard:
      PianoKeyboardStepView(store: store) { title, sub in
        showFeedback(title: title, sub: sub, symbol: "keyboard")
      }
    case .displayPower:
      PianoDisplayPowerStepView(store: store) { title, sub, sym in
        showFeedback(title: title, sub: sub, symbol: sym)
      }
    case .unlock:
      PianoUnlockStepView(model: lock, store: store)
    case .bootOta:
      PianoBootOtaStepView(store: store, onStartMacOS: onFinish)
    }
  }

  private var bottomBar: some View {
    HStack(spacing: 12) {
      Button {
        withAnimation(PianoOnboardingTheme.pageSpring) {
          _ = navigator.goBack()
        }
      } label: {
        HStack(spacing: 4) {
          Image(systemName: "chevron.left")
            .font(.system(size: 12, weight: .semibold))
          Text(PianoL10n.s(en: "Back", zh: "返回"))
            .font(.system(size: 13.5, weight: .medium))
        }
        .foregroundStyle(.secondary)
        .padding(.horizontal, 12)
        .frame(height: 38)
      }
      .buttonStyle(PianoTouchSpringButtonStyle())
      .accessibilityIdentifier("guide.back")
      .opacity(navigator.canGoBack ? 1 : 0)
      .disabled(!navigator.canGoBack)

      Spacer()

      HStack(spacing: 7) {
        ForEach(navigator.steps) { s in
          let isActive = (s == step)
          Button {
            withAnimation(PianoOnboardingTheme.pageSpring) {
              _ = navigator.jump(to: s)
            }
          } label: {
            Capsule()
              .fill(isActive
                    ? AnyShapeStyle(PianoOnboardingTheme.brandGradient)
                    : AnyShapeStyle(Color.primary.opacity(0.20)))
              .frame(width: isActive ? 22 : 7, height: 7)
              .animation(PianoOnboardingTheme.snappySpring, value: step)
          }
          .buttonStyle(.plain)
          .accessibilityIdentifier("guide.step.\(s.rawValue)")
        }
      }

      Spacer()

      HStack(spacing: 8) {
        if step.isOptionalStep && !lock.isOn {   // nothing set: the way on says so
          Button {
            withAnimation(PianoOnboardingTheme.pageSpring) {
              _ = navigator.goNext()
            }
          } label: {
            Text(PianoL10n.s(en: "Later", zh: "以后再说"))
              .font(.system(size: 13.5, weight: .semibold))
              .padding(.horizontal, 22)
              .frame(height: 40)
              .background(Color.primary.opacity(0.10), in: Capsule())
          }
          .buttonStyle(PianoTouchSpringButtonStyle())
          .disabled(lock.step == .working)
          .accessibilityIdentifier("guide.later")
        } else if step != .bootOta {
          Button {
            withAnimation(PianoOnboardingTheme.pageSpring) {
              _ = navigator.goNext()
            }
          } label: {
            Text(PianoL10n.s(en: "Continue", zh: "继续"))
              .font(.system(size: 13.5, weight: .semibold))
              .foregroundStyle(.white)
              .padding(.horizontal, 24)
              .frame(height: 40)
              .background(PianoOnboardingTheme.brandGradient, in: Capsule())
              .shadow(color: PianoOnboardingTheme.indigo.opacity(0.38), radius: 10, y: 4)
          }
          .buttonStyle(PianoTouchSpringButtonStyle())
          .accessibilityIdentifier("guide.next")
        } else {
          Color.clear.frame(width: 72, height: 38)
        }
      }
    }
    .padding(.horizontal, 22)
    .padding(.vertical, 14)
  }
}

// MARK: - Screen 1: Welcome "hello / 你好"

private struct PianoHelloStepView: View {
  let onContinue: () -> Void

  @Environment(\.colorScheme) private var scheme
  @State private var strokeProgress: CGFloat = 0.0
  @State private var cnVisible = false
  @State private var buttonVisible = false
  @State private var pulseHalo = false

  var body: some View {
    VStack(spacing: 0) {
      Spacer(minLength: 12)

      ZStack {
        PianoHelloCursiveShape()
          .trim(from: 0, to: strokeProgress)
          .stroke(
            PianoOnboardingTheme.indigo.opacity(scheme == .dark ? 0.45 : 0.22),
            style: StrokeStyle(lineWidth: 14, lineCap: .round, lineJoin: .round)
          )
          .blur(radius: 12)

        PianoHelloCursiveShape()
          .trim(from: 0, to: strokeProgress)
          .stroke(
            PianoOnboardingTheme.helloGradient(for: scheme),
            style: StrokeStyle(lineWidth: 6.5, lineCap: .round, lineJoin: .round)
          )
      }
      .frame(width: 320, height: 108)
      .contentShape(Rectangle())
      .onTapGesture {
        strokeProgress = 0.0
        withAnimation(.timingCurve(0.36, 0.04, 0.24, 1.0, duration: 1.85)) {
          strokeProgress = 1.0
        }
      }
      .accessibilityIdentifier("guide.hello")

      Text("你好")
        .font(.system(size: 28, weight: .light, design: .rounded))
        .tracking(cnVisible ? 7 : 2)
        .foregroundStyle(PianoOnboardingTheme.helloGradient(for: scheme))
        .opacity(cnVisible ? 0.92 : 0.0)
        .offset(y: cnVisible ? 0 : 8)
        .padding(.top, 6)

      Text("Xiaomi Pad 8 Pro · Native macOS 27.3")
        .font(.system(size: 13, weight: .medium, design: .rounded))
        .foregroundStyle(.secondary)
        .opacity(cnVisible ? 0.85 : 0.0)
        .padding(.top, 6)
        .padding(.bottom, 30)

      ZStack {
        Circle()
          .stroke(PianoOnboardingTheme.lavender.opacity(pulseHalo ? 0.0 : 0.55), lineWidth: 2)
          .frame(width: pulseHalo ? 88 : 58, height: pulseHalo ? 88 : 58)

        Button(action: onContinue) {
          ZStack {
            Circle()
              .fill(PianoOnboardingTheme.brandGradient)
              .overlay(
                Circle().stroke(Color.white.opacity(0.45), lineWidth: 1.1)
              )
            Image(systemName: "arrow.right")
              .font(.system(size: 22, weight: .semibold))
              .foregroundStyle(.white)
          }
          .frame(width: 60, height: 60)
          .shadow(color: PianoOnboardingTheme.indigo.opacity(0.48), radius: 16, y: 7)
        }
        .buttonStyle(PianoTouchSpringButtonStyle(pressedScale: 0.92))
        .accessibilityIdentifier("guide.begin")
      }
      .scaleEffect(buttonVisible ? 1.0 : 0.74)
      .opacity(buttonVisible ? 1.0 : 0.0)

      Spacer(minLength: 16)
    }
    .onAppear {
      strokeProgress = 0.0
      cnVisible = false
      buttonVisible = false
      pulseHalo = false

      withAnimation(.timingCurve(0.36, 0.04, 0.24, 1.0, duration: 1.9)) {
        strokeProgress = 1.0
      }
      DispatchQueue.main.asyncAfter(deadline: .now() + 1.05) {
        withAnimation(.spring(response: 0.62, dampingFraction: 0.82)) {
          cnVisible = true
        }
      }
      DispatchQueue.main.asyncAfter(deadline: .now() + 1.45) {
        withAnimation(PianoOnboardingTheme.bouncySpring) {
          buttonVisible = true
        }
        withAnimation(.easeOut(duration: 2.0).repeatForever(autoreverses: false)) {
          pulseHalo = true
        }
      }
    }
  }
}

// MARK: - Screen 2: The Lock Screen's Pattern or PIN

/// The board, the keys, the password's page and the wait are the touch lock's own (../TouchLock). Skipping changes nothing.
private struct PianoUnlockStepView: View {
  let model: PianoTouchLockModel
  @ObservedObject var store: PianoControlCenterStore
  @Environment(\.openURL) private var openURL
  static let usersPage = URL(string: "x-apple.systempreferences:com.apple.Users-Groups-Settings.extension")!

  var body: some View {
    Group {
      switch model.step {
      case .enter(let method): entry(method, again: false)
      case .again(let method): entry(method, again: true)
      case .password(let job):
        PianoTouchLockPassword(model: model, job: job) { if case .set(let method) = job { model.start(method) } }
          .frame(maxWidth: 460).frame(maxHeight: .infinity, alignment: .top).padding(.top, 20)   // above the on-screen keyboard
      case .working: PianoTouchLockWait()
      case .done(let text): done(text)
      case .home: home
      }
    }
    .accessibilityElement(children: .contain)
    .accessibilityIdentifier("guide.unlock")
  }

  private func heading(_ title: String, _ line: String? = nil, center: Bool = true) -> some View {
    VStack(alignment: center ? .center : .leading, spacing: 6) {
      Text(title).font(.system(size: 25, weight: .bold, design: .rounded)).accessibilityAddTraits(.isHeader)
      // What went wrong takes the line's place: the board does not move under the finger.
      if model.problem != nil { PianoTouchLockProblem(model: model).font(.system(size: 13.5)) } else if let line {
        Text(line).font(.system(size: 13.5)).foregroundStyle(.secondary)
      }
    }
    .multilineTextAlignment(center ? .center : .leading)
    .fixedSize(horizontal: false, vertical: true)
  }

  // MARK: Drawing a pattern or entering a PIN, twice

  private func entry(_ method: PianoTouchLockModel.Method, again: Bool) -> some View {
    ViewThatFits(in: .vertical) {
      upright(method, again)
      if method == .pin { upright(method, again, key: 54) }
      sideBySide(method, again)
      if method == .pin { sideBySide(method, again, key: 54) }
    }
    .frame(maxWidth: 640)
  }

  private func upright(_ method: PianoTouchLockModel.Method, _ again: Bool, key: CGFloat = 66) -> some View {
    VStack(spacing: 14) {
      entryHeading(method, again, center: true)
      PianoTouchLockPad(model: model, method: method, key: key)
      buttons(method, again)
      consequence.multilineTextAlignment(.center)
    }
    .frame(maxWidth: 440)
  }

  private func sideBySide(_ method: PianoTouchLockModel.Method, _ again: Bool, key: CGFloat = 66) -> some View {
    HStack(spacing: 28) {
      VStack(alignment: .leading, spacing: 18) {
        entryHeading(method, again, center: false)
        buttons(method, again)
        consequence
      }
      .frame(maxWidth: .infinity, alignment: .leading)
      PianoTouchLockPad(model: model, method: method, key: key).frame(width: 330)
    }
  }

  private func entryHeading(_ method: PianoTouchLockModel.Method, _ again: Bool, center: Bool) -> some View {
    switch (method, again) {
    case (.pattern, false):
      return heading(PianoL10n.s(en: "Draw a Pattern to Unlock", zh: "画一个解锁手势"),
                     PianoL10n.s(en: "One line that joins at least 4 dots", zh: "一笔连起至少 4 个点"), center: center)
    case (.pattern, true):
      return heading(PianoL10n.s(en: "Draw It Again", zh: "再画一次确认"), PianoL10n.s(en: "The same line once more", zh: "和刚才画的一样"), center: center)
    case (.pin, false):
      return heading(PianoL10n.s(en: "Choose a PIN", zh: "设一个数字 PIN"), PianoL10n.s(en: "4 to 8 digits", zh: "4 到 8 位数字"), center: center)
    case (.pin, true):
      return heading(PianoL10n.s(en: "Enter It Again", zh: "再输入一次确认"), PianoL10n.s(en: "The same digits once more", zh: "和刚才输入的一样"), center: center)
    }
  }

  private func buttons(_ method: PianoTouchLockModel.Method, _ again: Bool) -> some View {
    HStack(spacing: 12) {
      if method == .pattern {
        PianoPill(id: "guide.usePin", title: PianoL10n.s(en: "Use a PIN Instead", zh: "改用数字 PIN")) { model.start(.pin) }
      } else {
        PianoPill(id: "guide.usePattern", title: PianoL10n.s(en: "Use a Pattern", zh: "改用手势")) { model.start(.pattern) }
        if !again {
          PianoPill(id: "touchlock.next", title: PianoL10n.s(en: "Next", zh: "下一步"), primary: true, enabled: model.pinReady) { model.next() }
            .keyboardShortcut(.defaultAction)
        }
      }
    }
  }

  private var consequence: some View {
    Text(PianoL10n.s(en: "After a restart this lock screen comes first, not the desktop. The Mac password works there too.",
                     zh: "设置后，重启会先到这个锁屏，不再自动进入桌面；Mac 密码也能解锁。"))
      .font(.system(size: 12.5)).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
  }

  // MARK: Set, set before, or no service

  private func done(_ text: String) -> some View {
    VStack(spacing: 16) {
      finished(PianoL10n.s(en: "Your Lock Screen Is Ready", zh: "锁屏设好了"))
      Text(text).font(.system(size: 14)).multilineTextAlignment(.center).fixedSize(horizontal: false, vertical: true)
        .accessibilityIdentifier("touchlock.result")
      if model.status?.publicPassword == true {
        VStack(spacing: 12) {
          Text(model.status?.pattern == true
               ? PianoL10n.s(en: "This account still has the public default password. Change it, then set the pattern again in Piano Monitor › Touch Lock.",
                             zh: "这个账户还在用公开的默认密码，建议改掉；改完后，到 Piano Monitor 的“触控锁屏”里重新设置一次手势。")
               : PianoL10n.s(en: "This account still has the public default password. Change it, then set the PIN again in Piano Monitor › Touch Lock.",
                             zh: "这个账户还在用公开的默认密码，建议改掉；改完后，到 Piano Monitor 的“触控锁屏”里重新设置一次 PIN。"))
            .font(.system(size: 13.5)).multilineTextAlignment(.center).fixedSize(horizontal: false, vertical: true)
          PianoPill(id: "guide.changePassword", title: PianoL10n.s(en: "Change the Mac Password…", zh: "更改 Mac 密码…")) { openURL(Self.usersPage) }
        }
        .padding(16).background(Color.primary.opacity(0.06), in: RoundedRectangle(cornerRadius: 16, style: .continuous))
      }
    }
    .frame(maxWidth: 460)
  }

  private func finished(_ title: String) -> some View {
    VStack(spacing: 12) {
      Image(systemName: "checkmark.circle.fill").font(.system(size: 46)).foregroundStyle(PianoOnboardingTheme.green)
      Text(title).font(.system(size: 25, weight: .bold, design: .rounded)).accessibilityAddTraits(.isHeader)
    }
  }

  @ViewBuilder private var home: some View {
    VStack(spacing: 18) {
      if model.status == nil {
        if model.problem == nil { ProgressView() } else {
          heading(PianoL10n.s(en: "The Lock Screen", zh: "锁屏"))
          PianoPill(id: "guide.retry", title: PianoL10n.s(en: "Try Again", zh: "重试")) { Task { await model.openGuide() } }
        }
      } else {
        if model.isOn { finished(PianoL10n.s(en: "Your Lock Screen Is Set Up", zh: "锁屏已经设好了")) } else {
          heading(PianoL10n.s(en: "The Lock Screen Is Not On", zh: "触控锁屏没有打开"),
                  PianoL10n.s(en: "A PIN or a pattern is stored. Switch the touch lock on in the settings.", zh: "PIN 或手势已经保存，可以在设置里打开触控锁屏。"))
        }
        PianoPill(id: "guide.lockSettings", title: PianoL10n.s(en: "Touch Lock Settings…", zh: "触控锁屏设置…")) { store.openTouchUnlockSettings() }
      }
    }
    .frame(maxWidth: 460)
  }
}

// MARK: - Screen 3: Touch & Virtual Trackpad 4-Finger Switch

private struct PianoTouchStepView: View {
  @ObservedObject var store: PianoControlCenterStore
  let onModeFeedback: (PianoTouchMode) -> Void

  @Namespace private var modeNS
  @State private var ripples: [PianoTouchRipple] = []
  @State private var shockwaveCount = 0
  @State private var hasSwitched = false
  @State private var cursorOrbit = false
  @State private var initialSeq: UInt32 = 0

  private var isTrackpad: Bool { store.touchMode == .trackpad }

  var body: some View {
    VStack(spacing: 18) {
      VStack(spacing: 6) {
        Text(PianoL10n.s(en: "Direct Touch & Virtual Trackpad", zh: "直触屏幕，亦是触控板"))
          .font(.system(size: 25, weight: .bold, design: .rounded))
          .pianoStaggered(0)
        Text(PianoL10n.s(en: "Four-finger double-tap anywhere to switch between iPad-like touch and precision cursor",
                         zh: "四指双击屏幕任意位置，在平板直触与精准虚拟触控板间自由切换"))
          .font(.system(size: 13.5))
          .foregroundStyle(.secondary)
          .multilineTextAlignment(.center)
          .pianoStaggered(1)
      }

      ZStack {
        RoundedRectangle(cornerRadius: 24, style: .continuous)
          .fill(isTrackpad
                ? AnyShapeStyle(PianoOnboardingTheme.indigo.opacity(0.16))
                : AnyShapeStyle(Color.primary.opacity(0.06)))
          .overlay(
            RoundedRectangle(cornerRadius: 24, style: .continuous)
              .stroke(isTrackpad
                      ? PianoOnboardingTheme.lavender.opacity(0.65)
                      : Color.primary.opacity(0.14),
                      lineWidth: isTrackpad ? 1.5 : 1.0)
          )

        PianoShockwaveRing(
          trigger: shockwaveCount,
          color: isTrackpad ? PianoOnboardingTheme.lavender : PianoOnboardingTheme.sky
        )
        .frame(width: 118, height: 118)

        ForEach(ripples) { r in
          PianoExpandingRippleView(point: r.point, color: PianoOnboardingTheme.lavender)
        }

        if isTrackpad {
          Image(systemName: "cursorarrow.motionlines")
            .font(.system(size: 26, weight: .medium))
            .foregroundStyle(PianoOnboardingTheme.lavender)
            .offset(x: cursorOrbit ? 74 : -74, y: cursorOrbit ? -26 : 24)
            .allowsHitTesting(false)
        }

        VStack(spacing: 11) {
          PianoTouchModeMedallion(isTrackpad: isTrackpad)
          Text(isTrackpad
               ? PianoL10n.s(en: "Virtual Trackpad · Precision Pointer & Multi-Finger Gestures", zh: "虚拟触控板 · 单指移指针 · 双指滚动与缩放")
               : PianoL10n.s(en: "Direct Touch Mode · Native Multi-Touch Like iPad", zh: "直触模式 · 原生多点触控即点即达"))
            .font(.system(size: 15, weight: .semibold))
          Text(PianoL10n.s(en: "Tap the canvas or try a four-finger switch below", zh: "轻点画布体验水波反馈，或点击下方胶囊实时切换"))
            .font(.system(size: 12))
            .foregroundStyle(.secondary)
        }

        if hasSwitched {
          VStack {
            HStack {
              Spacer()
              Label(PianoL10n.s(en: "Switched Live", zh: "已实时切换"), systemImage: "checkmark.circle.fill")
                .font(.system(size: 11.5, weight: .semibold))
                .foregroundStyle(PianoOnboardingTheme.green)
                .padding(.horizontal, 10)
                .padding(.vertical, 5)
                .background(PianoOnboardingTheme.green.opacity(0.16), in: Capsule())
                .padding(14)
            }
            Spacer()
          }
        }
      }
      .frame(maxWidth: 530, minHeight: 204, maxHeight: 218)
      .clipShape(RoundedRectangle(cornerRadius: 24, style: .continuous))
      .contentShape(Rectangle())
      .gesture(
        SpatialTapGesture().onEnded { val in
          let r = PianoTouchRipple(point: val.location)
          ripples.append(r)
          DispatchQueue.main.asyncAfter(deadline: .now() + 0.70) {
            ripples.removeAll(where: { $0.id == r.id })
          }
        }
      )
      .accessibilityIdentifier("guide.touchPad")
      .pianoStaggered(2)

      HStack(spacing: 6) {
        ForEach(PianoTouchMode.allCases) { m in
          let active = store.touchMode == m
          Button {
            store.selectTouchMode(m)
            celebrate(m)
          } label: {
            Label(m.title, systemImage: m.symbolName)
              .font(.system(size: 13, weight: .semibold))
              .foregroundStyle(active ? .white : .primary)
              .padding(.horizontal, 18)
              .frame(height: 38)
              .background {
                if active {
                  Capsule()
                    .fill(PianoOnboardingTheme.brandGradient)
                    .matchedGeometryEffect(id: "touchModePill", in: modeNS)
                }
              }
          }
          .buttonStyle(PianoTouchSpringButtonStyle())
          .accessibilityIdentifier("guide.touchMode.\(m.rawValue)")
        }
      }
      .padding(4)
      .background(Color.primary.opacity(0.08), in: Capsule())
      .pianoStaggered(3)
    }
    .onAppear {
      initialSeq = store.touchModeSeq
      withAnimation(.easeInOut(duration: 2.6).repeatForever(autoreverses: true)) {
        cursorOrbit = true
      }
    }
    .onChange(of: store.touchModeSeq) { _, seq in
      guard seq != initialSeq else { return }
      celebrate(store.touchMode)
    }
  }

  private func celebrate(_ mode: PianoTouchMode) {
    withAnimation(PianoOnboardingTheme.bouncySpring) {
      hasSwitched = true
      shockwaveCount += 1
    }
    onModeFeedback(mode)
  }
}

// MARK: - Screen 4: Docked / Split / Floating Keyboard & Spacebar Cursor

private struct PianoKeyboardStepView: View {
  @ObservedObject var store: PianoControlCenterStore
  let onFeedback: (String, String) -> Void

  @Namespace private var kbdNS
  @State private var sampleText: String = ""
  @State private var cursorSlide: CGFloat = 0.0
  @FocusState private var fieldFocused: Bool

  var body: some View {
    VStack(spacing: 16) {
      VStack(spacing: 6) {
        Text(PianoL10n.s(en: "Liquid Glass Keyboard & Spacebar Cursor", zh: "三种键盘形态与空格光标"))
          .font(.system(size: 25, weight: .bold, design: .rounded))
          .pianoStaggered(0)
        Text(PianoL10n.s(en: "Auto-docks on text focus, splits for landscape thumbs, or floats anywhere; hold Spacebar to glide the cursor",
                         zh: "点按输入框自动弹出，支持底栏停靠、横屏分裂拇指与悬浮迷你；长按空格键滑动即可精准移动光标"))
          .font(.system(size: 13.2))
          .foregroundStyle(.secondary)
          .multilineTextAlignment(.center)
          .pianoStaggered(1)
      }

      // 3 Keyboard Layout Silhouette Cards
      HStack(spacing: 10) {
        ForEach(PianoOskLayoutMode.allCases) { m in
          let selected = store.oskMode == m
          Button {
            store.selectOskMode(m)
            onFeedback(
              m.shortTitle,
              PianoL10n.s(en: "Switch anytime in Piano Monitor", zh: "可随时在顶部控制中心一键切换")
            )
          } label: {
            VStack(spacing: 9) {
              ZStack(alignment: m == .floating ? .bottomTrailing : .bottom) {
                RoundedRectangle(cornerRadius: 11, style: .continuous)
                  .fill(LinearGradient(
                    colors: [
                      Color.primary.opacity(0.08),
                      PianoOnboardingTheme.indigo.opacity(selected ? 0.16 : 0.05),
                    ],
                    startPoint: .topLeading,
                    endPoint: .bottomTrailing
                  ))
                  .frame(height: 68)

                PianoMiniKeyboardPreview(mode: m, highlighted: selected)
                  .padding(6)
              }
              Text(m.shortTitle)
                .font(.system(size: 13, weight: .semibold))
            }
            .padding(10)
            .frame(maxWidth: .infinity)
            .background(Color.primary.opacity(selected ? 0.11 : 0.05),
                        in: RoundedRectangle(cornerRadius: 16, style: .continuous))
            .overlay {
              if selected {
                RoundedRectangle(cornerRadius: 16, style: .continuous)
                  .stroke(PianoOnboardingTheme.lavender, lineWidth: 2)
                  .matchedGeometryEffect(id: "oskCardBorder", in: kbdNS)
              } else {
                RoundedRectangle(cornerRadius: 16, style: .continuous)
                  .stroke(Color.primary.opacity(0.12), lineWidth: 1)
              }
            }
          }
          .buttonStyle(PianoTouchSpringButtonStyle())
          .accessibilityIdentifier("guide.osk.\(m.rawValue)")
        }
      }
      .frame(maxWidth: 540)
      .pianoStaggered(2)

      // Animated Spacebar Trackpad Cursor Strip + Live Input Sandbox
      VStack(spacing: 10) {
        HStack(spacing: 10) {
          Image(systemName: "keyboard")
            .font(.system(size: 16, weight: .semibold))
            .foregroundStyle(PianoOnboardingTheme.indigo)
          TextField(PianoL10n.s(en: "Tap here to test typing \"你好\"…", zh: "轻点此处试写一句「你好」…"),
                    text: $sampleText)
            .textFieldStyle(.plain)
            .font(.system(size: 14.5, weight: .medium))
            .focused($fieldFocused)
            .accessibilityIdentifier("guide.sample")
        }
        .padding(.horizontal, 14)
        .padding(.vertical, 10)
        .background(Color.primary.opacity(0.07), in: RoundedRectangle(cornerRadius: 14, style: .continuous))
        .overlay(
          RoundedRectangle(cornerRadius: 14, style: .continuous)
            .stroke(fieldFocused ? PianoOnboardingTheme.lavender.opacity(0.75) : Color.primary.opacity(0.12),
                    lineWidth: fieldFocused ? 1.4 : 1)
        )

        // Visual Spacebar Cursor Glide Indicator
        HStack(spacing: 10) {
          Image(systemName: "hand.point.up.braille.fill")
            .font(.system(size: 13, weight: .semibold))
            .foregroundStyle(PianoOnboardingTheme.sky)
          Text(PianoL10n.s(en: "Hold & slide Spacebar to move text caret smoothly",
                           zh: "长按空格键左右滑动，即可像触控板一样丝滑定位文本光标"))
            .font(.system(size: 12, weight: .medium))
            .foregroundStyle(.secondary)
          Spacer()
          ZStack {
            Capsule()
              .fill(Color.primary.opacity(0.10))
              .frame(width: 84, height: 20)
            Circle()
              .fill(PianoOnboardingTheme.brandGradient)
              .frame(width: 14, height: 14)
              .offset(x: cursorSlide)
          }
        }
        .padding(.horizontal, 6)
      }
      .frame(maxWidth: 540)
      .pianoStaggered(3)
    }
    .onAppear {
      withAnimation(.easeInOut(duration: 1.9).repeatForever(autoreverses: true)) {
        cursorSlide = 26
      }
      cursorSlide = -26
    }
  }
}

// MARK: - Screen 5: 120/144Hz ProMotion & 80% Battery / Screen-Off Auto-Sleep

private struct PianoDisplayPowerStepView: View {
  @ObservedObject var store: PianoControlCenterStore
  let onFeedback: (String, String, String) -> Void

  @Namespace private var rateNS

  var body: some View {
    VStack(spacing: 18) {
      VStack(spacing: 6) {
        Text(PianoL10n.s(en: "144Hz ProMotion & Smart Battery Care", zh: "高刷视界与智慧续航"))
          .font(.system(size: 25, weight: .bold, design: .rounded))
          .pianoStaggered(0)
        Text(PianoL10n.s(en: "3.2K panel presets, an optional stop at 80% charge, and deep sleep 15 seconds after the screen goes off",
                         zh: "3.2K 原生高刷档位实时生效；可选“充到 80% 就停”；熄屏 15 秒自动深睡"))
          .font(.system(size: 13.5))
          .foregroundStyle(.secondary)
          .multilineTextAlignment(.center)
          .pianoStaggered(1)
      }

      // One card for each rate the panel has
      HStack(spacing: 12) {
        ForEach(store.refreshPresets) { p in
          let sel = store.refreshPreset == p
          Button {
            store.selectRefreshPreset(p, showHUD: true)
            onFeedback(p.fullTitle, p.subtitle, p.symbolName)
          } label: {
            VStack(spacing: 8) {
              ZStack {
                Circle()
                  .fill(sel ? AnyShapeStyle(PianoOnboardingTheme.brandGradient) : AnyShapeStyle(Color.primary.opacity(0.08)))
                  .frame(width: 44, height: 44)
                Image(systemName: p.symbolName)
                  .font(.system(size: 18, weight: .semibold))
                  .foregroundStyle(sel ? .white : .primary)
              }
              Text("\(p.rawValue) Hz")
                .font(.system(size: 18, weight: .bold, design: .rounded).monospacedDigit())
              Text(p.shortTitle)
                .font(.system(size: 12.5, weight: .semibold))
              Text(p.subtitle)
                .font(.system(size: 10.8))
                .foregroundStyle(.secondary)
                .multilineTextAlignment(.center)
                .lineLimit(2)
            }
            .padding(14)
            .frame(maxWidth: .infinity, minHeight: 150)
            .background(Color.primary.opacity(sel ? 0.11 : 0.05),
                        in: RoundedRectangle(cornerRadius: 18, style: .continuous))
            .overlay {
              if sel {
                RoundedRectangle(cornerRadius: 18, style: .continuous)
                  .stroke(PianoOnboardingTheme.lavender, lineWidth: 2)
                  .matchedGeometryEffect(id: "onbRateBorder", in: rateNS)
              } else {
                RoundedRectangle(cornerRadius: 18, style: .continuous)
                  .stroke(Color.primary.opacity(0.12), lineWidth: 1)
              }
            }
          }
          .buttonStyle(PianoTouchSpringButtonStyle())
          .accessibilityIdentifier("guide.rate.\(p.rawValue)")
        }
      }
      .frame(maxWidth: 550)
      .pianoStaggered(2)

      // 3 Interactive Power & Display Toggle Pills
      HStack(spacing: 10) {
        togglePill(
          identifier: "guide.chargeLimit",
          active: store.chargeLimitOn,
          enabled: store.chargeLimitAvailable,
          symbol: "shield.checkered",
          title: PianoL10n.s(en: "Stop charging at 80%", zh: "充到 80% 就停")
        ) {
          store.toggleChargeLimit()
          onFeedback(
            store.chargeLimitOn
              ? PianoL10n.s(en: "Charging stops at 80%", zh: "充到 80% 就停")
              : PianoL10n.s(en: "Charges to 100%", zh: "充到 100%"),
            store.chargeLimitOn
              ? PianoL10n.s(en: "The battery will not get fuller than 80%; above that the charger runs the tablet",
                            zh: "电量不会超过 80%，之后由充电器直接给平板供电")
              : PianoL10n.s(en: "The battery fills up, then the charger runs the tablet", zh: "先把电池充满，再由充电器直接给平板供电"),
            "shield.checkered"
          )
        }

        togglePill(
          identifier: "guide.deepSleep",
          active: store.autoDeepSleepOn,
          enabled: store.powerSettingsAvailable,
          symbol: "moon.stars.fill",
          title: PianoL10n.s(en: "15s Screen-Off Sleep", zh: "灭屏自动深睡")
        ) {
          store.toggleAutoDeepSleep()
          onFeedback(
            store.autoDeepSleepOn
              ? PianoL10n.s(en: "Screen-Off Auto-Sleep On", zh: "灭屏自动深睡已开启")
              : PianoL10n.s(en: "Screen-Off Auto-Sleep Off", zh: "灭屏自动深睡已关闭"),
            PianoL10n.s(en: "Sleeps 15s after display off on battery unless busy", zh: "电池供电熄屏 15 秒无音频/下载时自动深睡"),
            "moon.stars.fill"
          )
        }

        togglePill(
          identifier: "guide.autoRotate",
          active: store.autoRotateOn,
          enabled: true,
          symbol: "rotate.right",
          title: PianoL10n.s(en: "Auto-Rotate", zh: "自动旋屏")
        ) {
          store.toggleAutoRotate()
          onFeedback(
            store.autoRotateOn
              ? PianoL10n.s(en: "Auto-Rotate Enabled", zh: "自动旋屏已开启")
              : PianoL10n.s(en: "Rotation Locked", zh: "屏幕方向已锁定"),
            PianoL10n.s(en: "Touch axes align automatically", zh: "显示与触控坐标自动同步旋转"),
            "rotate.right"
          )
        }
      }
      .pianoStaggered(3)
    }
  }

  private func togglePill(identifier: String, active: Bool, enabled: Bool, symbol: String, title: String, action: @escaping () -> Void) -> some View {
    Button(action: action) {
      HStack(spacing: 7) {
        Image(systemName: symbol)
          .font(.system(size: 13, weight: .semibold))
          .foregroundStyle(active ? PianoOnboardingTheme.green : .secondary)
        Text(title)
          .font(.system(size: 12.5, weight: .semibold))
      }
      .padding(.horizontal, 14)
      .frame(height: 38)
      .background(active ? PianoOnboardingTheme.indigo.opacity(0.22) : Color.primary.opacity(0.07), in: Capsule())
      .overlay(
        Capsule().stroke(
          active ? PianoOnboardingTheme.lavender.opacity(0.65) : Color.primary.opacity(0.14),
          lineWidth: 1
        )
      )
    }
    .buttonStyle(PianoTouchSpringButtonStyle())
    .disabled(!enabled)
    .accessibilityIdentifier(identifier)
  }
}

// MARK: - Screen 6: Multi-OS Dual-Boot & One-Click Wireless OTA Finale

private struct PianoBootOtaStepView: View {
  @ObservedObject var store: PianoControlCenterStore
  let onStartMacOS: () -> Void

  private let osItems: [(symbol: String, title: String, sub: String, color: Color)] = [
    ("desktopcomputer", "macOS 27.3", PianoL10n.s(en: "Native Adreno Metal", zh: "原生桌面主力"), Color(red: 0.20, green: 0.54, blue: 1.0)),
    ("power.circle.fill", "HyperOS", PianoL10n.s(en: "Stock Android", zh: "原厂安卓共存"), Color(red: 0.22, green: 0.78, blue: 0.46)),
    ("circle.hexagongrid.fill", "Ubuntu", PianoL10n.s(en: "Mainline Linux", zh: "主线 Linux"), Color(red: 0.96, green: 0.48, blue: 0.16)),
    ("wrench.and.screwdriver.fill", "Fastboot", PianoL10n.s(en: "One-Shot Maint", zh: "一键维护模式"), Color(red: 0.62, green: 0.52, blue: 0.98)),
  ]

  var body: some View {
    VStack(spacing: 18) {
      VStack(spacing: 6) {
        Text(PianoL10n.s(en: "Multi-OS Switch & Wireless OTA", zh: "多系统无缝切换与无线热更"))
          .font(.system(size: 25, weight: .bold, design: .rounded))
          .pianoStaggered(0)
        Text(PianoL10n.s(en: "Switch between macOS, HyperOS, Ubuntu and Fastboot, or upgrade over Wi-Fi without a computer",
                         zh: "在顶部菜单栏即可一键切换 macOS / HyperOS / Ubuntu，或免电脑无线在线升级系统"))
          .font(.system(size: 13.5))
          .foregroundStyle(.secondary)
          .multilineTextAlignment(.center)
          .pianoStaggered(1)
      }

      // 4 Multi-OS Constellation Tiles
      HStack(spacing: 10) {
        ForEach(osItems, id: \.title) { item in
          VStack(spacing: 7) {
            ZStack {
              RoundedRectangle(cornerRadius: 14, style: .continuous)
                .fill(item.color.opacity(0.18))
                .frame(width: 46, height: 46)
              Image(systemName: item.symbol)
                .font(.system(size: 20, weight: .semibold))
                .foregroundStyle(item.color)
            }
            Text(item.title)
              .font(.system(size: 13, weight: .bold, design: .rounded))
            Text(item.sub)
              .font(.system(size: 10.5))
              .foregroundStyle(.secondary)
              .lineLimit(1)
          }
          .padding(.vertical, 12)
          .padding(.horizontal, 8)
          .frame(maxWidth: .infinity)
          .background(Color.primary.opacity(0.06), in: RoundedRectangle(cornerRadius: 16, style: .continuous))
          .overlay(
            RoundedRectangle(cornerRadius: 16, style: .continuous)
              .stroke(Color.primary.opacity(0.12), lineWidth: 1)
          )
        }
      }
      .frame(maxWidth: 540)
      .pianoStaggered(2)

      // Lossless Wireless OTA Highlight Card
      HStack(spacing: 12) {
        ZStack {
          Circle()
            .fill(PianoOnboardingTheme.green.opacity(0.18))
            .frame(width: 40, height: 40)
          Image(systemName: "icloud.and.arrow.down.fill")
            .font(.system(size: 18, weight: .semibold))
            .foregroundStyle(PianoOnboardingTheme.green)
        }
        VStack(alignment: .leading, spacing: 2) {
          Text(PianoL10n.s(en: "Lossless One-Click Wireless OTA", zh: "一键无线热更新 · 100% 保留个人数据与应用"))
            .font(.system(size: 13.5, weight: .semibold))
          Text(PianoL10n.s(en: "Pre-stages & SHA-256 verifies updates in macOS before rebooting once to apply",
                           zh: "在 macOS 内预下载并 SHA-256 校验升级包，重启一次自动完成升级"))
            .font(.system(size: 11.5))
            .foregroundStyle(.secondary)
        }
        Spacer()
      }
      .padding(14)
      .frame(maxWidth: 540)
      .background(Color.primary.opacity(0.06), in: RoundedRectangle(cornerRadius: 16, style: .continuous))
      .overlay(
        RoundedRectangle(cornerRadius: 16, style: .continuous)
          .stroke(PianoOnboardingTheme.green.opacity(0.35), lineWidth: 1)
      )
      .pianoStaggered(3)

      // Primary Start CTA
      Button(action: onStartMacOS) {
        HStack(spacing: 8) {
          Text(PianoL10n.s(en: "Start Using macOS", zh: "开始使用 macOS"))
            .font(.system(size: 15, weight: .bold, design: .rounded))
          Image(systemName: "sparkles")
            .font(.system(size: 14, weight: .semibold))
        }
        .foregroundStyle(.white)
        .padding(.horizontal, 34)
        .frame(height: 46)
        .background(PianoOnboardingTheme.brandGradient, in: Capsule())
        .shadow(color: PianoOnboardingTheme.indigo.opacity(0.45), radius: 14, y: 6)
      }
      .buttonStyle(PianoTouchSpringButtonStyle(pressedScale: 0.94))
      .accessibilityIdentifier("guide.start")
      .padding(.top, 4)
      .pianoStaggered(4)
    }
  }
}
