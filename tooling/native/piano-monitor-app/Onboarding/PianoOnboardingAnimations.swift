// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// Copyright (c) 2026, Leo Zhang. All rights reserved.
//
// 144Hz Liquid Glass vector shapes, directional depth page transitions, tactile button physics,
// miniature Docked / Split / Floating keyboard previews, and ambient aurora backdrop for
// PianoMonitor First-Boot Touch Onboarding.
// Adapted from GuangYiDing/OPPO-Pad-Mini-macOS-Release tools/tablet/OPDTouchControl/Onboarding/OPDOnboardingAnimations.swift.

import SwiftUI

enum PianoOnboardingTheme {
  static let lavender = Color(red: 0.72, green: 0.65, blue: 0.98)
  static let indigo = Color(red: 0.32, green: 0.42, blue: 0.96)
  static let cobalt = Color(red: 0.20, green: 0.30, blue: 0.76)
  static let sky = Color(red: 0.16, green: 0.58, blue: 1.0)
  static let mint = Color(red: 0.16, green: 0.80, blue: 0.66)
  static let green = Color(red: 0.19, green: 0.82, blue: 0.35)

  static let brandGradient = LinearGradient(
    colors: [Color(red: 0.44, green: 0.54, blue: 0.99), indigo],
    startPoint: .topLeading,
    endPoint: .bottomTrailing
  )

  static func helloGradient(for scheme: ColorScheme) -> LinearGradient {
    if scheme == .dark {
      return LinearGradient(
        colors: [Color(red: 0.86, green: 0.84, blue: 1.0), .white, Color(red: 0.62, green: 0.78, blue: 1.0)],
        startPoint: .leading,
        endPoint: .trailing
      )
    } else {
      return LinearGradient(
        colors: [Color(red: 0.36, green: 0.40, blue: 0.92), cobalt, indigo],
        startPoint: .leading,
        endPoint: .trailing
      )
    }
  }

  static let pageSpring = Animation.spring(response: 0.44, dampingFraction: 0.86)
  static let snappySpring = Animation.spring(response: 0.32, dampingFraction: 0.78)
  static let bouncySpring = Animation.spring(response: 0.42, dampingFraction: 0.68)
}

extension AnyTransition {
  static func pianoOnboardingSlide(direction: Int) -> AnyTransition {
    let enterX: CGFloat = direction >= 0 ? 44 : -44
    let exitX: CGFloat = direction >= 0 ? -34 : 34
    return .asymmetric(
      insertion: .offset(x: enterX)
        .combined(with: .scale(scale: 0.975))
        .combined(with: .opacity),
      removal: .offset(x: exitX)
        .combined(with: .scale(scale: 0.985))
        .combined(with: .opacity)
    )
  }
}

struct PianoTouchSpringButtonStyle: ButtonStyle {
  var pressedScale: CGFloat = 0.95

  func makeBody(configuration: Configuration) -> some View {
    configuration.label
      .scaleEffect(configuration.isPressed ? pressedScale : 1.0)
      .opacity(configuration.isPressed ? 0.90 : 1.0)
      .animation(.spring(response: 0.22, dampingFraction: 0.74), value: configuration.isPressed)
  }
}

struct PianoStaggeredModifier: ViewModifier {
  let index: Int
  @State private var appeared = false

  func body(content: Content) -> some View {
    content
      .opacity(appeared ? 1.0 : 0.0)
      .offset(y: appeared ? 0 : 10)
      .onAppear {
        withAnimation(.spring(response: 0.46, dampingFraction: 0.84).delay(Double(index) * 0.05)) {
          appeared = true
        }
      }
  }
}

extension View {
  func pianoStaggered(_ index: Int) -> some View {
    modifier(PianoStaggeredModifier(index: index))
  }
}

struct PianoOnboardingAuroraBackdrop: View {
  let step: PianoOnboardingStep
  @Environment(\.colorScheme) private var scheme
  @State private var breathe = false

  private var orbOffsetA: CGSize {
    switch step {
    case .hello:        return CGSize(width: -150, height: -95)
    case .touch:        return CGSize(width: -110, height: -70)
    case .keyboard:     return CGSize(width: -165, height: -40)
    case .displayPower: return CGSize(width: -90, height: -110)
    case .unlock:       return CGSize(width: -140, height: -80)
    case .bootOta:      return CGSize(width: -130, height: -90)
    }
  }

  private var orbOffsetB: CGSize {
    switch step {
    case .hello:        return CGSize(width: 155, height: -75)
    case .touch:        return CGSize(width: 145, height: 60)
    case .keyboard:     return CGSize(width: 120, height: -85)
    case .displayPower: return CGSize(width: 150, height: 45)
    case .unlock:       return CGSize(width: 135, height: 70)
    case .bootOta:      return CGSize(width: 140, height: -60)
    }
  }

  var body: some View {
    ZStack {
      (scheme == .dark
        ? Color(red: 0.07, green: 0.08, blue: 0.14)
        : Color(red: 0.94, green: 0.95, blue: 0.99))

      Circle()
        .fill(PianoOnboardingTheme.lavender.opacity(scheme == .dark ? 0.30 : 0.42))
        .frame(width: 340, height: 340)
        .blur(radius: 76)
        .offset(
          x: orbOffsetA.width + (breathe ? 14 : -14),
          y: orbOffsetA.height + (breathe ? -10 : 10)
        )

      Circle()
        .fill(PianoOnboardingTheme.indigo.opacity(scheme == .dark ? 0.36 : 0.32))
        .frame(width: 360, height: 360)
        .blur(radius: 84)
        .offset(
          x: orbOffsetB.width + (breathe ? -16 : 16),
          y: orbOffsetB.height + (breathe ? 12 : -12)
        )

      Circle()
        .fill(PianoOnboardingTheme.sky.opacity(scheme == .dark ? 0.22 : 0.26))
        .frame(width: 300, height: 300)
        .blur(radius: 78)
        .offset(
          x: breathe ? 22 : -22,
          y: 155 + (breathe ? -8 : 8)
        )
    }
    .animation(.easeInOut(duration: 0.8), value: step)
    .onAppear {
      withAnimation(.easeInOut(duration: 5.5).repeatForever(autoreverses: true)) {
        breathe = true
      }
    }
    .allowsHitTesting(false)
  }
}

// Iconic Single-Flow Cursive "hello" Vector Shape
struct PianoHelloCursiveShape: Shape {
  func path(in rect: CGRect) -> Path {
    let sx = rect.width / 360.0
    let sy = rect.height / 120.0
    func pt(_ x: CGFloat, _ y: CGFloat) -> CGPoint {
      CGPoint(x: rect.minX + x * sx, y: rect.minY + y * sy)
    }

    var p = Path()
    p.move(to: pt(24, 88))
    p.addCurve(to: pt(64, 20),  control1: pt(42, 74),  control2: pt(62, 34))
    p.addCurve(to: pt(51, 24),  control1: pt(65, 11),  control2: pt(56, 12))
    p.addCurve(to: pt(32, 94),  control1: pt(43, 44),  control2: pt(34, 78))
    p.addCurve(to: pt(63, 54),  control1: pt(35, 76),  control2: pt(49, 54))
    p.addCurve(to: pt(70, 82),  control1: pt(73, 54),  control2: pt(73, 68))
    p.addCurve(to: pt(88, 86),  control1: pt(68, 92),  control2: pt(76, 95))
    p.addCurve(to: pt(124, 56), control1: pt(103, 74), control2: pt(121, 66))
    p.addCurve(to: pt(104, 56), control1: pt(126, 48), control2: pt(114, 46))
    p.addCurve(to: pt(110, 91), control1: pt(93, 67),  control2: pt(94, 87))
    p.addCurve(to: pt(155, 56), control1: pt(124, 94), control2: pt(141, 78))
    p.addCurve(to: pt(175, 14), control1: pt(168, 36), control2: pt(177, 20))
    p.addCurve(to: pt(155, 38), control1: pt(172, 9),  control2: pt(162, 18))
    p.addCurve(to: pt(156, 91), control1: pt(146, 62), control2: pt(144, 86))
    p.addCurve(to: pt(206, 50), control1: pt(169, 96), control2: pt(189, 76))
    p.addCurve(to: pt(223, 14), control1: pt(218, 31), control2: pt(226, 19))
    p.addCurve(to: pt(202, 40), control1: pt(219, 9),  control2: pt(209, 20))
    p.addCurve(to: pt(206, 91), control1: pt(194, 64), control2: pt(193, 86))
    p.addCurve(to: pt(248, 64), control1: pt(219, 96), control2: pt(236, 80))
    p.addCurve(to: pt(286, 58), control1: pt(258, 51), control2: pt(276, 47))
    p.addCurve(to: pt(273, 92), control1: pt(296, 69), control2: pt(290, 89))
    p.addCurve(to: pt(250, 66), control1: pt(257, 95), control2: pt(246, 81))
    p.addCurve(to: pt(287, 58), control1: pt(254, 51), control2: pt(272, 48))
    p.addCurve(to: pt(330, 56), control1: pt(298, 65), control2: pt(313, 64))
    return p
  }
}

struct PianoPatternPreviewPath: Shape {
  func path(in rect: CGRect) -> Path {
    let dx = rect.width / 3.0
    let dy = rect.height / 3.0
    func dot(_ col: Int, _ row: Int) -> CGPoint {
      CGPoint(x: rect.minX + dx * (CGFloat(col) + 0.5),
              y: rect.minY + dy * (CGFloat(row) + 0.5))
    }
    var p = Path()
    p.move(to: dot(0, 0))
    p.addLine(to: dot(1, 0))
    p.addLine(to: dot(2, 1))
    p.addLine(to: dot(1, 2))
    return p
  }
}

struct PianoTouchRipple: Identifiable {
  let id = UUID()
  let point: CGPoint
}

struct PianoExpandingRippleView: View {
  let point: CGPoint
  let color: Color
  @State private var expanded = false

  var body: some View {
    ZStack {
      Circle()
        .stroke(color.opacity(expanded ? 0 : 0.75), lineWidth: expanded ? 1.0 : 3.0)
        .frame(width: expanded ? 104 : 16, height: expanded ? 104 : 16)
      Circle()
        .fill(color.opacity(expanded ? 0 : 0.28))
        .frame(width: expanded ? 60 : 12, height: expanded ? 60 : 12)
    }
    .position(point)
    .onAppear {
      withAnimation(.easeOut(duration: 0.62)) {
        expanded = true
      }
    }
    .allowsHitTesting(false)
  }
}

struct PianoShockwaveRing: View {
  let trigger: Int
  let color: Color
  @State private var animating = false

  var body: some View {
    Circle()
      .stroke(color.opacity(animating ? 0.0 : 0.65), lineWidth: animating ? 1.0 : 4.0)
      .scaleEffect(animating ? 2.5 : 0.45)
      .opacity(trigger > 0 ? 1 : 0)
      .onChange(of: trigger) { _, _ in
        animating = false
        withAnimation(.easeOut(duration: 0.70)) {
          animating = true
        }
      }
      .allowsHitTesting(false)
  }
}

struct PianoMiniFluidCloudPill: View {
  let title: String
  let subtitle: String
  let symbol: String

  var body: some View {
    HStack(spacing: 10) {
      ZStack {
        Circle()
          .fill(Color.white.opacity(0.18))
          .frame(width: 28, height: 28)
        Image(systemName: symbol)
          .font(.system(size: 13, weight: .semibold))
          .foregroundStyle(.white)
      }
      VStack(alignment: .leading, spacing: 1) {
        Text(title)
          .font(.system(size: 12.5, weight: .semibold))
          .foregroundStyle(.white)
        Text(subtitle)
          .font(.system(size: 10.5, weight: .medium))
          .foregroundStyle(.white.opacity(0.78))
      }
    }
    .padding(.leading, 9)
    .padding(.trailing, 15)
    .padding(.vertical, 7)
    .background(Color.black.opacity(0.76), in: Capsule())
    .overlay(Capsule().stroke(Color.white.opacity(0.24), lineWidth: 0.8))
    .shadow(color: .black.opacity(0.32), radius: 14, y: 6)
  }
}

struct PianoTouchModeMedallion: View {
  let isTrackpad: Bool
  @State private var pulse = false

  var body: some View {
    ZStack {
      Circle()
        .fill((isTrackpad ? PianoOnboardingTheme.indigo : PianoOnboardingTheme.sky).opacity(0.36))
        .frame(width: 80, height: 80)
        .blur(radius: 18)

      RoundedRectangle(cornerRadius: 22, style: .continuous)
        .fill(LinearGradient(
          colors: isTrackpad
            ? [Color(red: 0.46, green: 0.52, blue: 0.98), Color(red: 0.24, green: 0.32, blue: 0.86)]
            : [Color(red: 0.32, green: 0.64, blue: 0.99), Color(red: 0.26, green: 0.42, blue: 0.94)],
          startPoint: .topLeading,
          endPoint: .bottomTrailing
        ))
        .overlay(
          RoundedRectangle(cornerRadius: 22, style: .continuous)
            .stroke(Color.white.opacity(0.45), lineWidth: 1.1)
        )
        .frame(width: 72, height: 72)
        .shadow(color: PianoOnboardingTheme.indigo.opacity(0.42), radius: 14, y: 6)

      if isTrackpad {
        ZStack(alignment: .bottomTrailing) {
          RoundedRectangle(cornerRadius: 9, style: .continuous)
            .fill(Color.white.opacity(0.18))
            .overlay(RoundedRectangle(cornerRadius: 9, style: .continuous).stroke(Color.white.opacity(0.48), lineWidth: 0.9))
            .frame(width: 44, height: 32)
            .overlay(
              HStack(spacing: 4) {
                ForEach(0..<4, id: \.self) { _ in
                  Circle().fill(Color.white.opacity(0.92)).frame(width: 4.8, height: 4.8)
                }
              }
              .offset(y: pulse ? -2.0 : 2.0)
            )
          Image(systemName: "cursorarrow.click.2")
            .font(.system(size: 15, weight: .semibold))
            .foregroundStyle(.white)
            .offset(x: 6, y: 6)
        }
      } else {
        ZStack {
          Circle()
            .stroke(Color.white.opacity(pulse ? 0.16 : 0.46), lineWidth: 1.4)
            .frame(width: pulse ? 48 : 34, height: pulse ? 48 : 34)
          Image(systemName: "hand.tap.fill")
            .font(.system(size: 27, weight: .medium))
            .foregroundStyle(.white)
        }
      }
    }
    .animation(PianoOnboardingTheme.snappySpring, value: isTrackpad)
    .onAppear {
      withAnimation(.easeInOut(duration: 1.8).repeatForever(autoreverses: true)) {
        pulse = true
      }
    }
  }
}

struct PianoMiniKeyboardPreview: View {
  let mode: PianoOskLayoutMode
  let highlighted: Bool

  var body: some View {
    let keyFill = highlighted ? Color.white.opacity(0.36) : Color.primary.opacity(0.18)
    let shellFill = highlighted
      ? AnyShapeStyle(PianoOnboardingTheme.brandGradient.opacity(0.90))
      : AnyShapeStyle(Color.primary.opacity(0.16))

    switch mode {
    case .split:
      HStack(spacing: 18) {
        halfBlock(cols: 4, keyFill: keyFill, shellFill: shellFill)
        halfBlock(cols: 4, keyFill: keyFill, shellFill: shellFill)
      }
    case .floating:
      halfBlock(cols: 6, keyFill: keyFill, shellFill: shellFill)
        .frame(width: 78)
    case .docked:
      halfBlock(cols: 9, keyFill: keyFill, shellFill: shellFill)
    }
  }

  private func halfBlock(cols: Int, keyFill: Color, shellFill: AnyShapeStyle) -> some View {
    VStack(spacing: 2.5) {
      ForEach(0..<2, id: \.self) { _ in
        HStack(spacing: 2) {
          ForEach(0..<cols, id: \.self) { _ in
            RoundedRectangle(cornerRadius: 1.8, style: .continuous)
              .fill(keyFill)
              .frame(height: 5)
          }
        }
      }
      HStack(spacing: 2) {
        RoundedRectangle(cornerRadius: 1.8, style: .continuous)
          .fill(keyFill)
          .frame(width: 10, height: 5)
        RoundedRectangle(cornerRadius: 2.2, style: .continuous)
          .fill(Color.white.opacity(highlighted ? 0.62 : 0.28))
          .frame(height: 5)
        RoundedRectangle(cornerRadius: 1.8, style: .continuous)
          .fill(keyFill)
          .frame(width: 10, height: 5)
      }
    }
    .padding(.horizontal, 4.5)
    .padding(.vertical, 4)
    .background(shellFill, in: RoundedRectangle(cornerRadius: 7, style: .continuous))
    .overlay(
      RoundedRectangle(cornerRadius: 7, style: .continuous)
        .stroke(Color.white.opacity(highlighted ? 0.44 : 0.16), lineWidth: 0.7)
    )
  }
}

struct PianoMenuBarBeaconPill: View {
  @State private var bounce = false

  var body: some View {
    HStack(spacing: 6) {
      Text(PianoL10n.s(en: "Always in the top menu bar", zh: "随时在顶部菜单栏呼出"))
        .font(.system(size: 11.5, weight: .semibold))
      Image(systemName: "arrow.up.right")
        .font(.system(size: 11, weight: .bold))
        .offset(x: bounce ? 1.5 : -1.0, y: bounce ? -1.5 : 1.0)
    }
    .foregroundStyle(PianoOnboardingTheme.indigo)
    .padding(.horizontal, 12)
    .padding(.vertical, 5)
    .background(PianoOnboardingTheme.indigo.opacity(0.14), in: Capsule())
    .overlay(Capsule().stroke(PianoOnboardingTheme.lavender.opacity(0.55), lineWidth: 0.9))
    .onAppear {
      withAnimation(.easeInOut(duration: 1.1).repeatForever(autoreverses: true)) {
        bounce = true
      }
    }
  }
}
