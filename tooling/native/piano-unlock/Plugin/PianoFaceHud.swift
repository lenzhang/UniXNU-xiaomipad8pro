// SPDX-License-Identifier: BSD-2-Clause-Patent AND MIT
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// Copyright (c) 2026 erhai-face contributors (MIT: the pill's size, place and motion; see NOTICE)
//
// Face unlock on the login window: a pill at the top while the camera looks, and a small button for another look when it does not.
// A face that is not the enrolled one gets no message: the pill goes, and the PIN pad is what it was.

import AppKit
import SwiftUI

@MainActor final class PianoFaceHudModel: ObservableObject {
    enum State: Int32 { case off, ready, looking, matched }
    @Published var state = State.off
}

struct PianoFaceHud: View {
    @ObservedObject var model: PianoFaceHudModel
    let look: () -> Void
    @State private var bright = false

    private var chinese: Bool { Locale.preferredLanguages.first?.hasPrefix("zh") ?? true }   // the PIN pad is Chinese

    var body: some View {
        ZStack {
            switch model.state {
            case .off:
                EmptyView()
            case .ready:
                Button(action: look) {
                    Image(systemName: "face.dashed").font(.system(size: 19, weight: .medium)).foregroundStyle(.white.opacity(0.8))
                        .frame(width: 44, height: 40).contentShape(Capsule())
                }
                .buttonStyle(.plain)
                .focusEffectDisabled()
                .background(Capsule().fill(.black.opacity(0.28)))
                .accessibilityLabel(chinese ? "用面容解锁" : "Unlock with your face")
            case .looking, .matched:
                HStack(spacing: 8) {
                    Image(systemName: model.state == .matched ? "lock.open.fill" : "face.dashed")
                        .font(.system(size: 17, weight: .semibold))
                        .opacity(model.state == .matched || bright ? 1 : 0.35)
                        .animation(.easeInOut(duration: 0.55).repeatForever(), value: bright)
                    Text(model.state == .matched ? (chinese ? "已解锁" : "Unlocked") : (chinese ? "请看屏幕" : "Look here"))
                        .font(.system(size: 15, weight: .medium))
                }
                .foregroundStyle(.white)
                .frame(width: 156, height: 40)
                .background(Capsule().fill(.black.opacity(0.82)))
                .transition(.scale(scale: 0.3, anchor: .top).combined(with: .opacity))
                .onAppear { bright = true }
                .onDisappear { bright = false }
                .accessibilityElement(children: .combine)
            }
        }
        .frame(width: PianoFaceHudView.size.width, height: PianoFaceHudView.size.height, alignment: .top)
        .animation(.spring(response: 0.45, dampingFraction: 0.75), value: model.state)
    }
}

// Only as large as the pill, so it takes no touch from the keys below it.
@objc(PianoFaceHudView) public final class PianoFaceHudView: NSView {
    static let size = NSSize(width: 160, height: 44)
    private let model = PianoFaceHudModel()

    init(look: @escaping () -> Void) {
        super.init(frame: NSRect(origin: .zero, size: Self.size))
        let hosting = PianoFirstTouchHostingView(rootView: PianoFaceHud(model: model, look: look))
        hosting.sizingOptions = []
        hosting.frame = bounds
        hosting.autoresizingMask = [.width, .height]
        hosting.appearance = NSAppearance(named: .darkAqua)
        addSubview(hosting)
    }
    required init?(coder: NSCoder) { nil }

    public override func hitTest(_ point: NSPoint) -> NSView? { model.state == .ready ? super.hitTest(point) : nil }
    func set(_ state: Int32) { model.state = .init(rawValue: state) ?? .off }
}

@_cdecl("PianoCreateFaceHud")
@MainActor public func PianoCreateFaceHud(_ look: @escaping @convention(block) () -> Void) -> Unmanaged<NSView> {
    Unmanaged.passRetained(PianoFaceHudView(look: look))
}

@_cdecl("PianoSetFaceHud")
@MainActor public func PianoSetFaceHud(_ view: NSView, _ state: Int32) {
    (view as? PianoFaceHudView)?.set(state)
}
