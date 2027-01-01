// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
//
// PianoPinPadView — Fullscreen Dark Clear Liquid Glass PIN, 3x3 Pattern & System Password
// Unlock UI for Xiaomi Pad 8 Pro (piano, 11.2" 3200x2136 Retina display, macOS 27.3.1 arm64e):
//   - Large touch-friendly 4/6-digit (4..8) PIN buttons, tapped or crossed in one line, & 3x3 gesture pattern grid
//   - Left / Center / Right one-handed offset layout for landscape & portrait
//   - Interactive hidden-trace privacy toggle (persisted live to vault preferences)
//   - One-tap fallback button "使用系统密码" (asks for PianoTouchKeyboard and focuses
//     NSSecureTextField; a touch QWERTY of its own is there while PianoTouchKeyboard is not)
// Adapted from GuangYiDing/OPPO-Pad-Mini-macOS-Release OPDPinPadView.swift (see NOTICE).

import AppKit
import Combine
import ImageIO
import SwiftUI

enum PianoUnlockMode: String {
    case pin
    case pattern
    case nativePassword
}

enum PianoHandedness: String, CaseIterable {
    case left
    case center
    case right

    var symbolName: String {
        switch self {
        case .left:   return "arrow.left.to.line"
        case .center: return "align.horizontal.center.fill"
        case .right:  return "arrow.right.to.line"
        }
    }
}

struct PianoUnlockStatusModel {
    var username: String = ""
    var accounts: [String] = []
    var pinEnabled: Bool = true
    var pinLength: Int = 4
    var patternEnabled: Bool = false
    var defaultMode: String = "pin"
    var handedness: String = "center"
    var hidePattern: Bool = false
    var failCount: Int = 0
    var cooldownRemaining: Int = 0
    var triesUntilNextLock: Int = 5
    var forceNativePassword: Bool = false
    var vaultCorrupt: Bool = false
    var oskAvailable: Bool = false
    var keyboardCoverAttached: Bool = false

    static func parse(json: String) -> PianoUnlockStatusModel {
        var m = PianoUnlockStatusModel()
        guard let data = json.data(using: .utf8),
              let dict = try? JSONSerialization.jsonObject(with: data) as? [String: Any] else {
            m.forceNativePassword = true
            m.vaultCorrupt = true
            return m
        }
        if let u = dict["username"] as? String, !u.isEmpty { m.username = u }
        if let a = dict["accounts"] as? [String] { m.accounts = a }
        if let v = dict["pinEnabled"] as? Bool { m.pinEnabled = v }
        if let v = dict["pinLength"] as? Int, v >= 4 && v <= 8 { m.pinLength = v }
        if let v = dict["patternEnabled"] as? Bool { m.patternEnabled = v }
        if let v = dict["defaultMode"] as? String { m.defaultMode = v }
        if let v = dict["handedness"] as? String { m.handedness = v }
        if let v = dict["hidePattern"] as? Bool { m.hidePattern = v }
        if let v = dict["failCount"] as? Int { m.failCount = v }
        if let v = dict["cooldownRemaining"] as? Int { m.cooldownRemaining = v }
        if let v = dict["triesUntilNextLock"] as? Int { m.triesUntilNextLock = v }
        if let v = dict["forceNativePassword"] as? Bool { m.forceNativePassword = v }
        if let v = dict["vaultCorrupt"] as? Bool { m.vaultCorrupt = v }
        if let v = dict["oskAvailable"] as? Bool { m.oskAvailable = v }
        if let v = dict["keyboardCoverAttached"] as? Bool { m.keyboardCoverAttached = v }
        return m
    }
}

// MARK: - Piano Still Wallpaper Backdrop Loader (fast downscaled thumbnail)

private func loadLockscreenBackdrop() -> NSImage? {
    let candidates = [
        "/usr/local/share/piano/wallpaper/still.png",
        "/System/Library/Desktop Pictures/.wallpapers/Sonoma Horizon/Sonoma Horizon.heic",
        "/System/Library/Desktop Pictures/Sonoma.heic",
        "/System/Library/Desktop Pictures/Mac Blue.heic",
        "/System/Library/Desktop Pictures/Radial Sky Blue.heic",
    ]
    for path in candidates {
        let url = URL(fileURLWithPath: path)
        guard let src = CGImageSourceCreateWithURL(url as CFURL, nil) else { continue }
        let opts: [CFString: Any] = [
            kCGImageSourceCreateThumbnailFromImageAlways: true,
            kCGImageSourceCreateThumbnailWithTransform: true,
            kCGImageSourceThumbnailMaxPixelSize: 2136,
        ]
        if let cg = CGImageSourceCreateThumbnailAtIndex(src, 0, opts as CFDictionary) {
            return NSImage(cgImage: cg, size: NSSize(width: cg.width, height: cg.height))
        }
    }
    return nil
}

// MARK: - Spring Shake Modifier

struct PianoShakeEffect: GeometryEffect {
    var animatableData: CGFloat

    func effectValue(size: CGSize) -> ProjectionTransform {
        let dx = sin(animatableData * .pi * 6.0) * 14.0 * (1.0 - min(animatableData, 1.0) * 0.25)
        return ProjectionTransform(CGAffineTransform(translationX: dx, y: 0))
    }
}

// MARK: - AppKit First-Responder Secure Text Field (receives piano-osk HID keystrokes directly)

struct PianoFocusableSecureField: NSViewRepresentable {
    @Binding var text: String
    let placeholder: String
    let onSubmit: () -> Void

    final class Coordinator: NSObject, NSTextFieldDelegate {
        var parent: PianoFocusableSecureField

        init(_ parent: PianoFocusableSecureField) {
            self.parent = parent
        }

        func controlTextDidChange(_ obj: Notification) {
            guard let field = obj.object as? NSSecureTextField else { return }
            if parent.text != field.stringValue {
                parent.text = field.stringValue
            }
        }

        func control(_ control: NSControl, textView: NSTextView, doCommandBy commandSelector: Selector) -> Bool {
            if commandSelector == #selector(NSResponder.insertNewline(_:)) {
                parent.onSubmit()
                return true
            }
            return false
        }
    }

    func makeCoordinator() -> Coordinator {
        Coordinator(self)
    }

    func makeNSView(context: Context) -> NSSecureTextField {
        let field = NSSecureTextField()
        field.delegate = context.coordinator
        field.isBordered = false
        field.drawsBackground = false
        field.focusRingType = .none
        field.font = NSFont.systemFont(ofSize: 19, weight: .medium)
        field.textColor = .white
        field.placeholderAttributedString = NSAttributedString(
            string: placeholder,
            attributes: [
                .foregroundColor: NSColor.white.withAlphaComponent(0.52),
                .font: NSFont.systemFont(ofSize: 18, weight: .regular),
            ]
        )
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.05) {
            field.window?.makeFirstResponder(field)
        }
        return field
    }

    func updateNSView(_ nsView: NSSecureTextField, context: Context) {
        context.coordinator.parent = self
        if nsView.stringValue != text {
            nsView.stringValue = text
        }
    }
}

// MARK: - Zero-Latency Touch-Down Circular Liquid Glass Digit Key

struct PianoPinDigitKey: View {
    let digit: Int
    let diameter: CGFloat
    let lit: Bool

    private static let letters = ["", "", "ABC", "DEF", "GHI", "JKL", "MNO", "PQRS", "TUV", "WXYZ"]

    var body: some View {
        let letters = Self.letters[digit]
        VStack(spacing: 1) {
            Text(String(digit))
                .font(.system(size: diameter * 0.40, weight: .regular, design: .rounded))
                .foregroundStyle(.white)
                .shadow(color: .black.opacity(0.45), radius: 2, y: 1)
            if !letters.isEmpty {
                Text(letters)
                    .font(.system(size: max(9, diameter * 0.125), weight: .semibold, design: .rounded))
                    .tracking(1.2)
                    .foregroundStyle(.white.opacity(0.68))
            }
        }
        .frame(width: diameter, height: diameter)
        .background(
            Circle().fill(lit ? Color.white.opacity(0.28) : Color.clear)
        )
        .contentShape(Circle())
        // Not interactive(): that lights the key a line began on until the finger lifts, also while the trace is hidden
        .glassEffect(.clear.tint(.black.opacity(0.18)), in: Circle())
        .overlay(
            Circle()
                .strokeBorder(
                    Color.white.opacity(lit ? 0.65 : 0.22),
                    lineWidth: lit ? 1.5 : 0.75
                )
        )
        .scaleEffect(lit ? 0.94 : 1.0)
        .animation(.easeOut(duration: 0.08), value: lit)
    }
}

// MARK: - The digits, tapped one by one or crossed in one line (the lock screen's pad and the setup window's)

struct PianoPinDigitPad<Leading: View, Trailing: View>: View {
    let layout: PianoPinPadLayout
    let hideTrace: Bool
    let isError: Bool
    let room: () -> Int            // digits that may still be entered; 0 while input is refused
    let onDigit: (Int) -> Void
    let onUnfinishedLine: () -> Void      // a finger that crossed two digits or more lifted while more were wanted
    @ViewBuilder let leading: Leading     // left and right of the 0
    @ViewBuilder let trailing: Trailing

    // One per finger, by the key it went down on. That key's gesture keeps the finger wherever it goes, so two thumbs that overlap
    // both count, and a slide never reaches the keys beside the 0.
    @State private var slides: [Int: PianoPinSlide] = [:]
    @State private var flashes: [Int: Int] = [:]
    @State private var flashCount = 0

    private static var space: String { "PianoPinDigitPad" }

    var body: some View {
        ZStack {
            if !hideTrace {
                Path { path in
                    for slide in slides.values where slide.digits.count > 1 || slide.held == nil {   // a tap draws nothing
                        path.addLines(slide.digits.map(layout.center(of:)) + (slide.spent ? [] : [slide.finger]))
                    }
                }
                .stroke(isError ? Color.red.opacity(0.85) : Color.white.opacity(0.88),
                        style: StrokeStyle(lineWidth: 5.5, lineCap: .round, lineJoin: .round))
                .allowsHitTesting(false)
            }
            ForEach(0..<10, id: \.self) { digit in
                PianoPinDigitKey(digit: digit, diameter: layout.keyDiameter, lit: isLit(digit))
                    .gesture(
                        DragGesture(minimumDistance: 0, coordinateSpace: .named(Self.space))
                            .onChanged { follow($0, from: digit) }
                            .onEnded { _ in
                                guard let slide = slides.removeValue(forKey: digit), slide.digits.count > 1, !slide.spent else { return }
                                onUnfinishedLine()
                            }
                    )
                    .accessibilityElement(children: .ignore)
                    .accessibilityLabel(String(digit))
                    .accessibilityAddTraits(.isButton)
                    .accessibilityIdentifier("touchlock.key\(digit)")
                    .accessibilityAction { if room() > 0 { onDigit(digit) } }
                    .position(layout.center(of: digit))
            }
            leading.position(layout.center(column: 0, row: 3))
            trailing.position(layout.center(column: 2, row: 3))
        }
        .frame(width: layout.size.width, height: layout.size.height)
        .coordinateSpace(.named(Self.space))
    }

    private func isLit(_ digit: Int) -> Bool {
        !hideTrace && (flashes[digit] != nil || slides.values.contains { $0.held == digit })
    }

    private func follow(_ value: DragGesture.Value, from digit: Int) {
        var slide: PianoPinSlide
        var entered: [Int] = []
        if let known = slides[digit], known.start == value.startLocation {
            slide = known
        } else {   // a new finger, also when the last one's end was never told
            slide = PianoPinSlide(start: value.startLocation)
            entered = slide.down(on: digit, room: room())
        }
        entered += slide.move(to: value.location, room: room() - entered.count, on: layout)
        slides[digit] = slide
        for digit in entered {
            flash(digit)
            onDigit(digit)
        }
    }

    private func flash(_ digit: Int) {
        flashCount += 1
        let mine = flashCount
        flashes[digit] = mine
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.22) {
            if flashes[digit] == mine { flashes[digit] = nil }
        }
    }
}

// MARK: - Built-In Fallback Touch QWERTY (shown only when piano-osk & keyboard cover are absent)

struct PianoFallbackTouchKeyboard: View {
    @Binding var text: String
    let onSubmit: () -> Void

    @State private var shifted = false
    @State private var symbols = false
    @State private var moreSymbols = false

    private let rowsLower = [
        ["q","w","e","r","t","y","u","i","o","p"],
        ["a","s","d","f","g","h","j","k","l"],
        ["z","x","c","v","b","n","m"],
    ]
    private let rowsSymbols = [
        ["1","2","3","4","5","6","7","8","9","0"],
        ["-","/",":",";","(",")","$","&","@","\""],
        [".",",","?","!","'","_","#","%","*","+"],
    ]
    private let rowsMoreSymbols = [
        ["[","]","{","}","#","%","^","*","+","="],
        ["_","\\","|","~","<",">","`","€","£","¥"],
        [".",",","?","!","'","\"","@","$","&","/"],
    ]

    var body: some View {
        VStack(spacing: 8) {
            let activeRows = symbols ? (moreSymbols ? rowsMoreSymbols : rowsSymbols) : rowsLower
            ForEach(0..<activeRows.count, id: \.self) { r in
                HStack(spacing: 6) {
                    if r == 2 && !symbols {
                        keyButton(symbol: shifted ? "shift.fill" : "shift", width: 56, active: shifted) {
                            shifted.toggle()
                        }
                    } else if r == 2 && symbols {
                        keyButton(label: moreSymbols ? "123" : "#+=", width: 56, active: moreSymbols) {
                            moreSymbols.toggle()
                        }
                    }
                    ForEach(Array(activeRows[r].enumerated()), id: \.offset) { _, ch in
                        let display = (!symbols && shifted) ? ch.uppercased() : ch
                        keyButton(label: display, width: nil, active: false) {
                            text.append(display)
                            if shifted { shifted = false }
                        }
                    }
                    if r == 2 {
                        keyButton(symbol: "delete.left", width: 56, active: false) {
                            if !text.isEmpty { text.removeLast() }
                        }
                    }
                }
            }
            HStack(spacing: 8) {
                keyButton(label: symbols ? "ABC" : "123", width: 80, active: symbols) {
                    symbols.toggle()
                    if !symbols { moreSymbols = false }
                }
                keyButton(label: "空格", width: nil, active: false) {
                    text.append(" ")
                }
                keyButton(symbol: "return", width: 96, active: true) {
                    onSubmit()
                }
            }
        }
        .padding(12)
        .glassEffect(.clear.tint(.black.opacity(0.22)), in: RoundedRectangle(cornerRadius: 22, style: .continuous))
    }

    @ViewBuilder
    private func keyButton(label: String? = nil,
                           symbol: String? = nil,
                           width: CGFloat?,
                           active: Bool,
                           action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Group {
                if let sym = symbol {
                    Image(systemName: sym)
                        .font(.system(size: 16, weight: .semibold))
                } else if let lbl = label {
                    Text(lbl)
                        .font(.system(size: 17, weight: .medium, design: .rounded))
                }
            }
            .foregroundStyle(.white)
            .frame(maxWidth: width == nil ? .infinity : width, minHeight: 46, maxHeight: 46)
            .background(
                RoundedRectangle(cornerRadius: 10, style: .continuous)
                    .fill(active ? Color.accentColor.opacity(0.55) : Color.white.opacity(0.14))
            )
            .contentShape(RoundedRectangle(cornerRadius: 10, style: .continuous))
        }
        .buttonStyle(.plain)
        .focusEffectDisabled()
    }
}

// MARK: - Main Fullscreen Liquid Glass Unlock View

// The page takes the first touch itself. It comes up while another process is in front, so its window is often not the key window
// yet, and macOS then spends the first touch on making it so: the first line or digit was lost (W-468).
final class PianoFirstTouchHostingView<Content: View>: NSHostingView<Content> {
    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }
}

struct PianoUnlockRootView: View {
    let initialStatus: PianoUnlockStatusModel
    private let standIn: Bool   // LockCover.h's picture of this page: its clock moves when told, its pad is faint and takes nothing
    let onVerifyPin: (String, @escaping (Bool, String?, UInt32, UInt32, UInt32, Bool) -> Void) -> Void
    let onVerifyPattern: (String, @escaping (Bool, String?, UInt32, UInt32, UInt32, Bool) -> Void) -> Void
    let onVerifyNative: (String, String, @escaping (Bool, String?, UInt32, UInt32, UInt32, Bool) -> Void) -> Void
    let onUpdatePrefs: (String, String, Bool) -> Void
    let onFetchStatus: (@escaping (String) -> Void) -> Void
    let onSetOskVisible: (Bool, @escaping (Bool, Bool, Bool) -> Void) -> Void

    @State private var backdrop: NSImage? = loadLockscreenBackdrop()
    @State private var now: Date = Date()
    @State private var status: PianoUnlockStatusModel
    @State private var mode: PianoUnlockMode
    @State private var handedness: PianoHandedness
    @State private var hidePattern: Bool

    @State private var enteredPin: String = ""
    @FocusState private var takesKeys: Bool
    @State private var nativePassword: String = ""
    @State private var isVerifying: Bool = false
    @State private var isUnlocked: Bool = false
    @State private var isErrorState: Bool = false
    @State private var shakeTrigger: CGFloat = 0
    @State private var bannerMessage: String = ""
    @State private var cooldownSec: Int = 0
    @State private var forceNative: Bool = false

    @State private var oskActive: Bool = false
    @State private var oskAsked: Bool = false   // an answer is on its way
    @State private var showInlineKeyboardOverride: Bool = false

    private let clockTimer: AnyPublisher<Date, Never>

    init(initialStatus: PianoUnlockStatusModel,
         standIn: Bool = false,
         onVerifyPin: @escaping (String, @escaping (Bool, String?, UInt32, UInt32, UInt32, Bool) -> Void) -> Void,
         onVerifyPattern: @escaping (String, @escaping (Bool, String?, UInt32, UInt32, UInt32, Bool) -> Void) -> Void,
         onVerifyNative: @escaping (String, String, @escaping (Bool, String?, UInt32, UInt32, UInt32, Bool) -> Void) -> Void,
         onUpdatePrefs: @escaping (String, String, Bool) -> Void,
         onFetchStatus: @escaping (@escaping (String) -> Void) -> Void,
         onSetOskVisible: @escaping (Bool, @escaping (Bool, Bool, Bool) -> Void) -> Void) {
        self.initialStatus = initialStatus
        self.standIn = standIn
        clockTimer = standIn
            ? NotificationCenter.default.publisher(for: Notification.Name("PianoLockCoverClock")).map { _ in Date() }.eraseToAnyPublisher()
            : Timer.publish(every: 1.0, on: .main, in: .common).autoconnect().eraseToAnyPublisher()
        self.onVerifyPin = onVerifyPin
        self.onVerifyPattern = onVerifyPattern
        self.onVerifyNative = onVerifyNative
        self.onUpdatePrefs = onUpdatePrefs
        self.onFetchStatus = onFetchStatus
        self.onSetOskVisible = onSetOskVisible

        _status = State(initialValue: initialStatus)
        _handedness = State(initialValue: PianoHandedness(rawValue: initialStatus.handedness) ?? .center)
        _hidePattern = State(initialValue: initialStatus.hidePattern)
        _cooldownSec = State(initialValue: initialStatus.cooldownRemaining)
        _forceNative = State(initialValue: initialStatus.forceNativePassword)
        _oskActive = State(initialValue: initialStatus.oskAvailable && !initialStatus.keyboardCoverAttached)

        let initMode: PianoUnlockMode
        var initBanner = ""
        if initialStatus.forceNativePassword || initialStatus.vaultCorrupt || (!initialStatus.pinEnabled && !initialStatus.patternEnabled) {
            initMode = .nativePassword
            if initialStatus.vaultCorrupt {
                initBanner = "保险库不可用，请使用系统密码登录"
            } else if initialStatus.forceNativePassword {
                initBanner = "错误次数过多，请使用系统密码登录以重置"
            }
        } else if initialStatus.defaultMode == "pattern" && initialStatus.patternEnabled {
            initMode = .pattern
        } else if initialStatus.pinEnabled {
            initMode = .pin
        } else {
            initMode = .pattern
        }
        _mode = State(initialValue: initMode)
        _bannerMessage = State(initialValue: initBanner)
    }

    private let island = piano_island_shown()   // in this boot (IslandStrip.h)
    private var liveness: Double { standIn ? 0.45 : 1 }

    private var dateFormatter: DateFormatter {
        let f = DateFormatter()
        f.locale = Locale(identifier: "zh_CN")
        f.dateFormat = "M月d日 EEEE"
        return f
    }

    private var timeFormatter: DateFormatter {
        let f = DateFormatter()
        f.dateFormat = "HH:mm"
        return f
    }

    // Said again while the page stands: every second beside the password, whose keyboard may come or go, else every fifth.
    private func repeatOskWord(_ second: Int) {
        guard !isUnlocked, !oskAsked, mode == .nativePassword || second % 5 == 0 else { return }
        syncOskForMode(mode)
    }

    private func syncOskForMode(_ targetMode: PianoUnlockMode) {
        let wantOsk = (targetMode == .nativePassword)
        oskAsked = true
        onSetOskVisible(wantOsk) { active, avail, cover in
            oskAsked = false
            status.oskAvailable = avail
            status.keyboardCoverAttached = cover
            oskActive = wantOsk && active
        }
    }

    private func switchToSystemPassword() {
        enteredPin = ""
        if mode != .nativePassword { status.defaultMode = mode.rawValue }   // the way back leads to the pad it was left from
        mode = .nativePassword
        oskActive = status.oskAvailable && !status.keyboardCoverAttached   // until the answer
        syncOskForMode(.nativePassword)
    }

    private func triggerErrorShake(_ msg: String) {
        bannerMessage = msg
        isErrorState = true
        withAnimation(.linear(duration: 0.38)) {
            shakeTrigger += 1.0
        }
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.55) {
            isErrorState = false
        }
    }

    private var pinRoom: Int {
        guard !isVerifying, !isUnlocked, cooldownSec <= 0, !forceNative else { return 0 }
        return max(0, status.pinLength - enteredPin.count)
    }

    private func handleDigit(_ d: Int) {
        guard pinRoom > 0 else { return }
        enteredPin.append(String(d))
        if enteredPin.count == status.pinLength {
            submitPin(enteredPin)
        }
    }

    // The digits of a keyboard: they type the PIN, also while the pattern is shown.
    private func handleKey(_ press: KeyPress) -> KeyPress.Result {
        if press.characters == "\u{7f}" {   // the delete key; SwiftUI's .delete is U+0008, which it does not send
            if !enteredPin.isEmpty { enteredPin.removeLast() }
            return .handled
        }
        guard status.pinEnabled, press.modifiers.isDisjoint(with: [.command, .control, .option]), press.characters.utf8.count == 1,
              let key = press.characters.utf8.first, (0x30...0x39).contains(key) else { return .ignored }
        if mode == .pattern {
            enteredPin = ""
            mode = .pin
        }
        handleDigit(Int(key) - 0x30)
        return .handled
    }

    // One line is one whole try. Digits left from a line that missed one would make the next touch complete the PIN and send it.
    private func handleUnfinishedLine() {
        let count = enteredPin.count
        enteredPin = ""
        triggerErrorShake("只划到 \(count) 位，请一笔划完")
    }

    private func submitPin(_ pin: String) {
        isVerifying = true
        onVerifyPin(pin) { ok, errCode, failCnt, cdRem, triesLeft, forceNat in
            isVerifying = false
            if ok {
                isUnlocked = true
                bannerMessage = ""
                return
            }
            enteredPin = ""
            handleAuthFailure(errCode: errCode, failCnt: Int(failCnt), cdRem: Int(cdRem),
                              triesLeft: Int(triesLeft), forceNat: forceNat)
        }
    }

    private func submitPattern(_ nodes: [Int]) {
        guard !isVerifying, !isUnlocked, cooldownSec <= 0, !forceNative else { return }
        if nodes.count < 4 {
            triggerErrorShake("至少连接 4 个点")
            return
        }
        let patStr = nodes.map(String.init).joined(separator: "-")
        isVerifying = true
        onVerifyPattern(patStr) { ok, errCode, failCnt, cdRem, triesLeft, forceNat in
            isVerifying = false
            if ok {
                isUnlocked = true
                bannerMessage = ""
                return
            }
            handleAuthFailure(errCode: errCode, failCnt: Int(failCnt), cdRem: Int(cdRem),
                              triesLeft: Int(triesLeft), forceNat: forceNat)
        }
    }

    private func submitNativePassword() {
        guard !isVerifying, !nativePassword.isEmpty else { return }
        isVerifying = true
        let pw = nativePassword
        onVerifyNative(status.username, pw) { ok, _, _, _, _, _ in
            isVerifying = false
            if ok {
                isUnlocked = true
                nativePassword = ""
                bannerMessage = ""
            } else {
                nativePassword = ""
                triggerErrorShake("系统密码错误，请重试")
            }
        }
    }

    private func handleAuthFailure(errCode: String?, failCnt: Int, cdRem: Int, triesLeft: Int, forceNat: Bool) {
        status.failCount = failCnt
        status.triesUntilNextLock = triesLeft
        if errCode == "system_password_changed" {
            forceNative = true
            switchToSystemPassword()
            triggerErrorShake("系统密码已变更，请使用系统密码登录并重新录入 PIN/手势")
            return
        }
        if errCode == "vault_corrupt" || errCode == "daemon_unreachable" {
            forceNative = true
            switchToSystemPassword()
            triggerErrorShake("保险库异常，已自动切换至系统密码")
            return
        }
        if errCode == "helper_unrecognised" {
            forceNative = true
            switchToSystemPassword()
            triggerErrorShake("安全校验异常，请使用系统密码登录")
            return
        }
        if forceNat {
            forceNative = true
            switchToSystemPassword()
            triggerErrorShake("错误次数过多，已强制切换至系统密码")
            return
        }
        if cdRem > 0 {
            cooldownSec = cdRem
            triggerErrorShake("已退避锁定，请 \(cdRem) 秒后重试")
            return
        }
        if triesLeft > 0 {
            triggerErrorShake("验证失败，还剩 \(triesLeft) 次机会")
        } else {
            triggerErrorShake("验证失败，请重试")
        }
    }

    var body: some View {
        GeometryReader { geo in
            let isLandscape = geo.size.width >= geo.size.height

            ZStack {
                if let img = backdrop {
                    Image(nsImage: img)
                        .resizable()
                        .aspectRatio(contentMode: .fill)
                        .frame(width: geo.size.width, height: geo.size.height)
                        .clipped()
                        .blur(radius: 16)
                        .overlay(Color.black.opacity(0.36))
                } else {
                    LinearGradient(
                        colors: [Color(red: 0.06, green: 0.09, blue: 0.16), Color(red: 0.02, green: 0.03, blue: 0.07)],
                        startPoint: .topLeading,
                        endPoint: .bottomTrailing
                    )
                }

                if mode == .nativePassword {
                    nativePasswordScreenLayout(geo: geo)
                } else if isLandscape {
                    landscapeLayout(geo: geo)
                } else {
                    portraitLayout(geo: geo)
                }
            }
            .frame(width: geo.size.width, height: geo.size.height)
        }
        .ignoresSafeArea()
        .onAppear {
            if !standIn { syncOskForMode(mode) }
        }
        .onReceive(clockTimer) { t in
            now = t
            guard !standIn else { return }
            repeatOskWord(Int(t.timeIntervalSince1970))
            if cooldownSec > 0 {
                cooldownSec -= 1
                if cooldownSec > 0 {
                    bannerMessage = "已退避锁定，请 \(cooldownSec) 秒后重试"
                } else {
                    bannerMessage = ""
                }
            }
        }
    }

    @ViewBuilder
    private func portraitLayout(geo: GeometryProxy) -> some View {
        VStack(spacing: 0) {
            // Below the face unlock hint: with macOS's Dynamic Island it ends 86 points down at the largest text, 95 at the normal one.
            clockHeader(compact: false)
                .padding(.top, max(island ? 88 : 48, geo.size.height * 0.06))

            Spacer(minLength: 16)

            HStack(spacing: 0) {
                if handedness == .right || handedness == .center { Spacer(minLength: 0) }

                unlockCluster(geo: geo)

                if handedness == .left || handedness == .center { Spacer(minLength: 0) }
            }
            .padding(.horizontal, handedness == .center ? 28 : 44)

            Spacer(minLength: 20)

            bottomActionBar
                .opacity(liveness)
                .padding(.bottom, max(30, geo.size.height * 0.038))
        }
    }

    @ViewBuilder
    private func landscapeLayout(geo: GeometryProxy) -> some View {
        VStack(spacing: 0) {
            Spacer(minLength: 18)
            HStack(alignment: .center, spacing: 36) {
                if handedness == .right {
                    clockHeader(compact: true)
                        .frame(maxWidth: geo.size.width * 0.40)
                    Spacer(minLength: 16)
                    unlockCluster(geo: geo)
                        .padding(.trailing, 44)
                } else if handedness == .left {
                    unlockCluster(geo: geo)
                        .padding(.leading, 44)
                    Spacer(minLength: 16)
                    clockHeader(compact: true)
                        .frame(maxWidth: geo.size.width * 0.40)
                } else {
                    Spacer(minLength: 12)
                    clockHeader(compact: true)
                        .frame(maxWidth: geo.size.width * 0.36)
                    Spacer(minLength: 24)
                    unlockCluster(geo: geo)
                    Spacer(minLength: 12)
                }
            }
            .padding(.horizontal, 36)
            Spacer(minLength: 14)
            bottomActionBar
                .opacity(liveness)
                .padding(.bottom, 26)
        }
    }

    // PianoTouchKeyboard stands across the bottom of the screen here (TouchKeyboard.m fieldIsLow): everything is above it, and below
    // macOS's Dynamic Island, whose strip is 45 points (IslandStrip.h).
    @ViewBuilder
    private func nativePasswordScreenLayout(geo: GeometryProxy) -> some View {
        let keyboard: CGFloat = (oskActive && !status.keyboardCoverAttached)
            ? CGFloat(touch_height(Float(geo.size.width), Float(geo.size.height)))
            : 0

        VStack(spacing: 18) {
            // Less when the page's own keyboard is there as well
            Spacer(minLength: 30).frame(maxHeight: max(48, geo.size.height * 0.08))

            clockHeader(compact: true)

            unlockCluster(geo: geo)

            Spacer(minLength: 0)

            bottomActionBar
                .opacity(liveness)
                .padding(.bottom, keyboard > 0 ? keyboard + 12 : 26)
        }
        .padding(.horizontal, 32)
    }

    @ViewBuilder
    private func clockHeader(compact: Bool) -> some View {
        VStack(spacing: compact ? 6 : 10) {
            Text(dateFormatter.string(from: now))
                .font(.system(size: compact ? 18 : 22, weight: .semibold, design: .rounded))
                .foregroundStyle(.white.opacity(0.92))
                .shadow(color: .black.opacity(0.4), radius: 4, y: 1)

            Text(timeFormatter.string(from: now))
                .font(.system(size: compact ? 68 : 88, weight: .bold, design: .rounded))
                .monospacedDigit()
                .foregroundStyle(.white)
                .shadow(color: .black.opacity(0.42), radius: 8, y: 2)

            // The system password is for any account: a tap goes to the next one.
            if mode == .nativePassword && status.accounts.count > 1 && !isUnlocked {
                Button(action: nextAccount) { accountCapsule(symbol: "person.2.fill") }
                    .buttonStyle(.plain)
                    .focusEffectDisabled()
            } else {
                accountCapsule(symbol: isUnlocked ? "lock.open.fill" : "lock.fill")
            }
        }
    }

    private func nextAccount() {
        guard !isVerifying else { return }
        let at = status.accounts.firstIndex(of: status.username) ?? -1
        status.username = status.accounts[(at + 1) % status.accounts.count]
        nativePassword = ""
    }

    private func accountCapsule(symbol: String) -> some View {
        HStack(spacing: 8) {
            Image(systemName: symbol)
                .font(.system(size: 13, weight: .semibold))
                .foregroundStyle(.white.opacity(0.92))
            Text(status.username)
                .font(.system(size: 15, weight: .semibold, design: .rounded))
        }
        .foregroundStyle(.white.opacity(0.92))
        .padding(.horizontal, 16)
        .padding(.vertical, 6)
        .contentShape(Capsule())
        .glassEffect(.clear.tint(.black.opacity(0.18)), in: Capsule())
    }

    @ViewBuilder
    private func unlockCluster(geo: GeometryProxy) -> some View {
        VStack(spacing: 16) {
            if !bannerMessage.isEmpty || cooldownSec > 0 {
                HStack(spacing: 7) {
                    Image(systemName: cooldownSec > 0 ? "clock.badge.exclamationmark" : "exclamationmark.triangle.fill")
                        .font(.system(size: 13, weight: .semibold))
                    Text(cooldownSec > 0 ? "已退避锁定，请 \(cooldownSec) 秒后重试" : bannerMessage)
                        .font(.system(size: 14, weight: .medium, design: .rounded))
                        .lineLimit(2)
                        .multilineTextAlignment(.center)
                }
                .foregroundStyle(.white)
                .padding(.horizontal, 16)
                .padding(.vertical, 8)
                .glassEffect(.clear.tint(Color.red.opacity(0.32)), in: Capsule())
                .transition(.opacity)
            }

            if isUnlocked {
                VStack(spacing: 14) {
                    Image(systemName: "lock.open.fill")
                        .font(.system(size: 36, weight: .semibold))
                        .foregroundStyle(.white)
                    ProgressView()
                        .controlSize(.regular)
                        .tint(.white)
                    Text("已解锁，正在进入桌面...")
                        .font(.system(size: 15, weight: .medium, design: .rounded))
                        .foregroundStyle(.white.opacity(0.92))
                }
                .padding(.horizontal, 28)
                .padding(.vertical, 24)
                .glassEffect(.clear.tint(.black.opacity(0.18)), in: RoundedRectangle(cornerRadius: 24, style: .continuous))
            } else if mode != .nativePassword {
                Group {
                    if mode == .pin { pinPadContent(layout: .lockScreen(for: geo.size)) } else { patternContent(geo: geo) }
                }
                .focusable()
                .focusEffectDisabled()
                .focused($takesKeys)
                .onKeyPress(phases: .down, action: handleKey)
                .onAppear { takesKeys = true }
            } else {
                nativePasswordContent(geo: geo)
            }
        }
        .modifier(PianoShakeEffect(animatableData: shakeTrigger))
        .opacity(liveness)
    }

    @ViewBuilder
    private func pinPadContent(layout: PianoPinPadLayout) -> some View {
        VStack(spacing: 20) {
            HStack(spacing: 18) {
                ForEach(0..<status.pinLength, id: \.self) { i in
                    let filled = i < enteredPin.count
                    Circle()
                        .fill(
                            filled
                                ? (isErrorState ? Color.red : Color.white.opacity(hidePattern ? 0.55 : 1.0))
                                : Color.clear
                        )
                        .frame(width: 15, height: 15)
                        .overlay(
                            Circle().strokeBorder(
                                isErrorState ? Color.red.opacity(0.95) : Color.white.opacity(0.85),
                                lineWidth: 1.8
                            )
                        )
                        .scaleEffect(filled && !hidePattern ? 1.15 : 1.0)
                        .animation(.spring(response: 0.14, dampingFraction: 0.7), value: filled)
                }
            }
            .padding(.bottom, 4)

            PianoPinDigitPad(
                layout: layout,
                hideTrace: hidePattern,
                isError: isErrorState,
                room: { pinRoom },
                onDigit: handleDigit,
                onUnfinishedLine: handleUnfinishedLine
            ) {
                if status.patternEnabled {
                    iconCircleKey(symbol: "point.3.connected.trianglepath.dotted", diameter: layout.keyDiameter) {
                        enteredPin = ""
                        mode = .pattern
                        onUpdatePrefs("pattern", handedness.rawValue, hidePattern)
                    }
                }
            } trailing: {
                iconCircleKey(symbol: "delete.left", diameter: layout.keyDiameter) {
                    if !enteredPin.isEmpty { enteredPin.removeLast() }
                }
                .opacity(enteredPin.isEmpty ? 0.45 : 1.0)
            }
        }
        // Drawn below the pad without a place of its own in the layout, so that no key moves for it.
        .overlay(alignment: .bottom) {
            Text("可以点按，也可以一笔划过数字")
                .font(.system(size: 13, weight: .medium, design: .rounded))
                .foregroundStyle(.white.opacity(0.72))
                .shadow(color: .black.opacity(0.45), radius: 2, y: 1)
                .fixedSize()
                .alignmentGuide(.bottom) { $0[.top] - 12 }
                .allowsHitTesting(false)
        }
    }

    @ViewBuilder
    private func iconCircleKey(symbol: String, diameter: CGFloat, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Image(systemName: symbol)
                .font(.system(size: diameter * 0.28, weight: .semibold))
                .foregroundStyle(.white)
                .frame(width: diameter, height: diameter)
                .contentShape(Circle())
                .glassEffect(.clear.tint(.black.opacity(0.18)).interactive(), in: Circle())
                .overlay(Circle().strokeBorder(Color.white.opacity(0.18), lineWidth: 0.75))
        }
        .buttonStyle(.plain)
        .focusEffectDisabled()
    }

    @ViewBuilder
    private func patternContent(geo: GeometryProxy) -> some View {
        let gridSz = PianoDisplayGeometry.patternGridSize(for: geo.size)

        VStack(spacing: 14) {
            Text(hidePattern ? "绘制手势（隐藏轨迹模式）" : "绘制九宫格手势解锁")
                .font(.system(size: 16, weight: .medium, design: .rounded))
                .foregroundStyle(.white.opacity(0.88))

            PianoPatternGridView(
                gridSize: gridSz,
                hideTrail: hidePattern,
                isDisabled: isVerifying || cooldownSec > 0 || forceNative,
                isError: isErrorState
            ) { nodes in
                submitPattern(nodes)
            }
            .padding(14)
            .glassEffect(.clear.tint(.black.opacity(0.18)), in: RoundedRectangle(cornerRadius: 32, style: .continuous))
        }
    }

    @ViewBuilder
    private func nativePasswordContent(geo: GeometryProxy) -> some View {
        let cardW = min(geo.size.width - 56, 560.0)
        let needsFallbackKbd = showInlineKeyboardOverride || (!oskActive && !status.keyboardCoverAttached)

        VStack(spacing: 14) {
            HStack(spacing: 10) {
                Image(systemName: "key.fill")
                    .font(.system(size: 16, weight: .semibold))
                    .foregroundStyle(.white.opacity(0.85))
                PianoFocusableSecureField(
                    text: $nativePassword,
                    placeholder: "输入 macOS 系统密码",
                    onSubmit: submitNativePassword
                )
                .frame(height: 28)

                if oskActive || status.keyboardCoverAttached {
                    Button(action: { showInlineKeyboardOverride.toggle() }) {
                        Image(systemName: showInlineKeyboardOverride ? "keyboard.chevron.compact.down" : "keyboard")
                            .font(.system(size: 16, weight: .medium))
                            .foregroundStyle(.white.opacity(0.75))
                    }
                    .buttonStyle(.plain)
                    .focusEffectDisabled()
                }

                Button(action: submitNativePassword) {
                    Image(systemName: "arrow.right.circle.fill")
                        .font(.system(size: 26, weight: .semibold))
                        .foregroundStyle(.white)
                }
                .buttonStyle(.plain)
                .focusEffectDisabled()
                .disabled(nativePassword.isEmpty || isVerifying)
            }
            .padding(.horizontal, 18)
            .padding(.vertical, 12)
            .frame(width: min(cardW, 420))
            .glassEffect(.clear.tint(.black.opacity(0.22)), in: Capsule())
            .overlay(Capsule().strokeBorder(Color.white.opacity(0.28), lineWidth: 1.0))

            if needsFallbackKbd {
                PianoFallbackTouchKeyboard(text: $nativePassword) {
                    submitNativePassword()
                }
                .frame(width: cardW)
            }
        }
    }

    @ViewBuilder
    private var bottomActionBar: some View {
        HStack(spacing: 12) {
            // Mode switch pill (PIN <-> Pattern)
            if !forceNative && mode != .nativePassword {
                if mode == .pin && status.patternEnabled {
                    pillButton(symbol: "point.3.connected.trianglepath.dotted", title: "手势解锁") {
                        enteredPin = ""
                        mode = .pattern
                        onUpdatePrefs("pattern", handedness.rawValue, hidePattern)
                    }
                } else if mode == .pattern && status.pinEnabled {
                    pillButton(symbol: "circle.grid.3x3.fill", title: "PIN 解锁") {
                        mode = .pin
                        onUpdatePrefs("pin", handedness.rawValue, hidePattern)
                    }
                }
            }

            // Left / Center / Right one-handed offset layout switcher
            if mode != .nativePassword {
                HStack(spacing: 2) {
                    ForEach(PianoHandedness.allCases, id: \.self) { h in
                        Button(action: {
                            withAnimation(.spring(response: 0.28, dampingFraction: 0.82)) {
                                handedness = h
                            }
                            onUpdatePrefs(mode == .pattern ? "pattern" : "pin", h.rawValue, hidePattern)
                        }) {
                            Image(systemName: h.symbolName)
                                .font(.system(size: 14, weight: .semibold))
                                .foregroundStyle(handedness == h ? .black : .white.opacity(0.88))
                                .frame(width: 38, height: 34)
                                .background(
                                    Capsule().fill(handedness == h ? Color.white.opacity(0.92) : Color.clear)
                                )
                                .contentShape(Capsule())
                        }
                        .buttonStyle(.plain)
                        .focusEffectDisabled()
                    }
                }
                .padding(4)
                .glassEffect(.clear.tint(.black.opacity(0.18)), in: Capsule())

                // Says what a tap does, as the buttons beside it: with the state on it, people who wanted to see the line hid it
                pillButton(
                    symbol: hidePattern ? "eye.fill" : "eye.slash.fill",
                    title: hidePattern ? "显示轨迹" : "隐藏轨迹"
                ) {
                    hidePattern.toggle()
                    onUpdatePrefs(mode == .pattern ? "pattern" : "pin", handedness.rawValue, hidePattern)
                }
            }

            // Always-available one-tap "使用系统密码" fallback (+ piano-osk)
            if mode == .nativePassword {
                if !forceNative && (status.pinEnabled || status.patternEnabled) {
                    let returnToPattern = (!status.pinEnabled || (status.defaultMode == "pattern" && status.patternEnabled))
                    pillButton(
                        symbol: returnToPattern ? "point.3.connected.trianglepath.dotted" : "circle.grid.3x3.fill",
                        title: returnToPattern ? "返回手势" : "返回 PIN"
                    ) {
                        nativePassword = ""
                        status.username = initialStatus.username
                        let target: PianoUnlockMode = returnToPattern ? .pattern : .pin
                        mode = target
                        syncOskForMode(target)
                    }
                }
            } else {
                pillButton(symbol: "keyboard", title: "使用系统密码") {
                    switchToSystemPassword()
                }
            }
        }
    }

    @ViewBuilder
    private func pillButton(symbol: String, title: String, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            HStack(spacing: 7) {
                Image(systemName: symbol)
                    .font(.system(size: 14, weight: .semibold))
                Text(title)
                    .font(.system(size: 14, weight: .medium, design: .rounded))
            }
            .foregroundStyle(.white)
            .padding(.horizontal, 16)
            .padding(.vertical, 10)
            .contentShape(Capsule())
            .glassEffect(.clear.tint(.black.opacity(0.18)).interactive(), in: Capsule())
            .overlay(Capsule().strokeBorder(Color.white.opacity(0.22), lineWidth: 0.75))
        }
        .buttonStyle(.plain)
        .focusEffectDisabled()
    }
}

// MARK: - C Entrypoint for PianoUnlockMechanism.mm

@_cdecl("PianoCreateUnlockRootView")
public func PianoCreateUnlockRootView(
    _ initialStatusJson: NSString,
    _ onVerifyPin: @escaping @convention(block) (NSString, @escaping @convention(block) (ObjCBool, NSString?, UInt32, UInt32, UInt32, ObjCBool) -> Void) -> Void,
    _ onVerifyPattern: @escaping @convention(block) (NSString, @escaping @convention(block) (ObjCBool, NSString?, UInt32, UInt32, UInt32, ObjCBool) -> Void) -> Void,
    _ onVerifyNative: @escaping @convention(block) (NSString, NSString, @escaping @convention(block) (ObjCBool, NSString?, UInt32, UInt32, UInt32, ObjCBool) -> Void) -> Void,
    _ onUpdatePrefs: @escaping @convention(block) (NSString, NSString, ObjCBool) -> Void,
    _ onFetchStatus: @escaping @convention(block) (@escaping @convention(block) (NSString) -> Void) -> Void,
    _ onSetOskVisible: @escaping @convention(block) (ObjCBool, (@convention(block) (ObjCBool, ObjCBool, ObjCBool) -> Void)?) -> Void
) -> Unmanaged<NSView> {
    let model = PianoUnlockStatusModel.parse(json: initialStatusJson as String)
    let root = PianoUnlockRootView(
        initialStatus: model,
        onVerifyPin: { pin, cb in
            onVerifyPin(pin as NSString) { ok, err, fc, cd, tl, fn in
                cb(ok.boolValue, err as String?, fc, cd, tl, fn.boolValue)
            }
        },
        onVerifyPattern: { pat, cb in
            onVerifyPattern(pat as NSString) { ok, err, fc, cd, tl, fn in
                cb(ok.boolValue, err as String?, fc, cd, tl, fn.boolValue)
            }
        },
        onVerifyNative: { user, pw, cb in
            onVerifyNative(user as NSString, pw as NSString) { ok, err, fc, cd, tl, fn in
                cb(ok.boolValue, err as String?, fc, cd, tl, fn.boolValue)
            }
        },
        onUpdatePrefs: { dm, hand, hp in
            onUpdatePrefs(dm as NSString, hand as NSString, ObjCBool(hp))
        },
        onFetchStatus: { cb in
            onFetchStatus { json in
                cb(json as String)
            }
        },
        onSetOskVisible: { vis, cb in
            onSetOskVisible(ObjCBool(vis)) { active, avail, cover in
                cb(active.boolValue, avail.boolValue, cover.boolValue)
            }
        }
    )
    let hv = PianoFirstTouchHostingView(rootView: root)
    hv.appearance = NSAppearance(named: .darkAqua)
    return Unmanaged.passRetained(hv)
}

// MARK: - C Entrypoint for LockCover.h

final class PianoStandInHostingView<Content: View>: NSHostingView<Content> {
    override func hitTest(_ point: NSPoint) -> NSView? { nil }
}

@_cdecl("PianoCreateLockCover")
public func PianoCreateLockCover(_ statusJson: NSString) -> Unmanaged<NSView> {
    let hv = PianoStandInHostingView(rootView: PianoUnlockRootView(
        initialStatus: .parse(json: statusJson as String), standIn: true,
        onVerifyPin: { _, _ in }, onVerifyPattern: { _, _ in }, onVerifyNative: { _, _, _ in },
        onUpdatePrefs: { _, _, _ in }, onFetchStatus: { _ in }, onSetOskVisible: { _, _ in }))
    hv.appearance = NSAppearance(named: .darkAqua)
    return Unmanaged.passRetained(hv)
}
