// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The real lock screen view with a pointer on its PIN pad: what reaches the PIN check when it taps, slides and does both.
// pin_pad_view_test [PICTURE.png]   also writes the pad with a half drawn line there
import AppKit
import SwiftUI

@main @MainActor
struct PianoPinPadViewTest {
    static var checked: [String] = []
    static var answer: ((Bool, String?, UInt32, UInt32, UInt32, Bool) -> Void)?

    static func pump(_ seconds: Double = 0.03) { RunLoop.main.run(until: Date(timeIntervalSinceNow: seconds)) }

    // As PianoUnlockWindow. It never is the key window here: the state the page is in when it has just come up on the tablet, where
    // the system took the first touch for itself unless the view under it accepts it (W-468).
    final class KeyableWindow: NSWindow { override var canBecomeKey: Bool { true } }

    @MainActor final class Screen {
        let window: NSWindow
        let host: NSView
        let pad: PianoPinPadLayout
        var origin = CGPoint.zero   // the pad's corner in the window, from its top left

        init(_ size: CGSize, _ status: String) {
            let model = PianoUnlockStatusModel.parse(json: "{\"username\":\"macos\",\"pinEnabled\":true,\"pinLength\":4\(status)}")
            let root = PianoUnlockRootView(
                initialStatus: model,
                onVerifyPin: { pin, done in checked.append(pin); answer = done },
                onVerifyPattern: { _, _ in }, onVerifyNative: { _, _, _ in }, onUpdatePrefs: { _, _, _ in }, onFetchStatus: { _ in },
                onSetOskVisible: { _, _ in })
            host = PianoFirstTouchHostingView(rootView: root)
            host.appearance = NSAppearance(named: .darkAqua)
            // Far outside every display: nothing shows on this Mac
            window = KeyableWindow(contentRect: CGRect(origin: CGPoint(x: -20000, y: -20000), size: size), styleMask: [.borderless], backing: .buffered, defer: false)
            window.isReleasedWhenClosed = false
            window.contentView = host
            window.orderBack(nil)
            pad = .lockScreen(for: size)
            pump(0.3)
            // Where the view put the keys, asked of the view itself
            func frame(_ id: String) -> CGRect? {
                func find(_ node: AnyObject) -> CGRect? {
                    if node.accessibilityIdentifier?() == id { return node.accessibilityFrame?() }
                    for child in node.accessibilityChildren?() ?? [] { if let found = find(child as AnyObject) { return found } }
                    return nil
                }
                return find(host).map { window.convertFromScreen($0) }
            }
            guard let one = frame("touchlock.key1"), let zero = frame("touchlock.key0") else { fatalError("no keys at \(size)") }
            origin = CGPoint(x: one.midX - pad.center(of: 1).x, y: size.height - one.midY - pad.center(of: 1).y)
            let there = CGPoint(x: zero.midX - origin.x, y: size.height - zero.midY - origin.y), want = pad.center(of: 0)
            precondition(abs(there.x - want.x) < 1 && abs(there.y - want.y) < 1, "the 0 is at \(there), the layout says \(want)")
            precondition(origin.x >= 0 && origin.y >= 0 && origin.y + pad.size.height + 40 < size.height, "the pad leaves the screen at \(size)")
        }

        func send(_ type: NSEvent.EventType, _ point: CGPoint) {
            let at = CGPoint(x: origin.x + point.x, y: host.bounds.height - origin.y - point.y)
            window.sendEvent(NSEvent.mouseEvent(with: type, location: at, modifierFlags: [], timestamp: ProcessInfo.processInfo.systemUptime,
                                                windowNumber: window.windowNumber, context: nil, eventNumber: 0, clickCount: 1, pressure: 1)!)
            pump()
        }
        func type(_ characters: String, _ code: UInt16 = 0) {
            for kind in [NSEvent.EventType.keyDown, .keyUp] {
                window.sendEvent(NSEvent.keyEvent(with: kind, location: .zero, modifierFlags: [], timestamp: ProcessInfo.processInfo.systemUptime,
                                                  windowNumber: window.windowNumber, context: nil, characters: characters,
                                                  charactersIgnoringModifiers: characters, isARepeat: false, keyCode: code)!)
                pump()
            }
        }
        func tap(_ digit: Int) { send(.leftMouseDown, pad.center(of: digit)); send(.leftMouseUp, pad.center(of: digit)) }
        func slide(_ points: [CGPoint], lift: Bool = true) {
            send(.leftMouseDown, points[0])
            points.dropFirst().forEach { send(.leftMouseDragged, $0) }
            if lift { send(.leftMouseUp, points.last!) }
        }
        func slide(_ digits: Int..., lift: Bool = true) { slide(digits.map(pad.center(of:)), lift: lift) }

        func picture(_ path: String) {
            // This window as the window server composes it: cacheDisplay leaves the glass and the blur out
            typealias Capture = @convention(c) (CGRect, UInt32, UInt32, UInt32) -> Unmanaged<CGImage>?
            let capture = unsafeBitCast(dlsym(UnsafeMutableRawPointer(bitPattern: -2), "CGWindowListCreateImage"), to: Capture.self)
            pump(0.1)
            guard let image = capture(.null, 1 << 3, UInt32(window.windowNumber), 1)?.takeRetainedValue() else { fatalError("no picture") }
            try! NSBitmapImageRep(cgImage: image).representation(using: .png, properties: [:])!.write(to: URL(fileURLWithPath: path))
        }
    }

    static func expect(_ want: [String], _ what: String) {
        guard checked == want else { fputs("FAIL: \(what): \(checked.count) checks, wanted \(want.count)\n", stderr); exit(1) }
        checked = []
    }
    static func wrong() { answer?(false, "wrong", 1, 0, 4, false); pump(0.7) }

    static func main() {
        _ = NSApplication.shared
        NSApp.setActivationPolicy(.accessory)   // no Dock icon
        NSApp.finishLaunching()
        // SwiftUI builds its accessibility tree once a client asked this process for anything
        DispatchQueue.global().async {
            var windows: CFTypeRef?
            _ = AXUIElementCopyAttributeValue(AXUIElementCreateApplication(getpid()), kAXWindowsAttribute as CFString, &windows)
        }
        pump(0.3)
        for size in [CGSize(width: 1600, height: 1068), CGSize(width: 1068, height: 1600)] {
            let screen = Screen(size, "")
            for digit in [1, 1, 0, 9] { screen.tap(digit) }
            expect(["1109"], "four taps")
            wrong()
            let again = Screen(size, "")   // the message of a wrong PIN moves the pad
            again.slide(1, 3, 9)
            expect(["1236"], "one line, the fourth digit ends it")
            let mixed = Screen(size, "")
            mixed.tap(5)
            mixed.slide(1, 6)
            expect([], "a line that ends too soon is not sent")
            mixed.tap(6)
            expect([], "and leaves nothing behind that one more touch would complete")
            for digit in [7, 8, 9] { mixed.tap(digit) }
            expect(["6789"], "the next digits are a new try")
            let short = Screen(size, "")
            short.slide(1, 3)
            short.slide(1, 3, 9)
            expect(["1236"], "a line drawn again counts alone")
            let still = Screen(size, "")
            still.slide(1, 3, 9, lift: false)
            expect(["1236"], "the finger is still down")
            wrong()
            still.send(.leftMouseDragged, still.pad.center(of: 1))
            still.send(.leftMouseDragged, still.pad.center(of: 9))
            still.send(.leftMouseUp, still.pad.center(of: 9))
            still.slide(1, 4, 5, 8)
            expect(["1458"], "only that slide: the next one counts")
            let keys = Screen(size, "")
            let delete = keys.pad.center(column: 2, row: 3)
            keys.slide([keys.pad.center(of: 9), delete, keys.pad.center(of: 0), keys.pad.center(of: 8), keys.pad.center(of: 7)])
            expect(["9087"], "a slide over the delete key deletes nothing")
            let deleting = Screen(size, "")
            deleting.tap(1)
            deleting.slide([delete, delete])
            for digit in [2, 3, 4, 5] { deleting.tap(digit) }
            expect(["2345"], "the delete key itself")
            let typed = Screen(size, "")
            for key in ["1", "x", "0", "9"] { typed.type(key) }
            typed.type("\u{7f}", 51)
            for key in ["2", "5"] { typed.type(key) }
            expect(["1025"], "a keyboard's digits and its delete key, no letter")
            wrong()
            typed.type("7"); typed.tap(8); typed.type("9"); typed.tap(0)
            expect(["7890"], "keys and taps together, after a wrong PIN")
            let pattern = Screen(size, ",\"patternEnabled\":true")
            pattern.send(.leftMouseDown, pattern.pad.center(column: 0, row: 3)); pattern.send(.leftMouseUp, pattern.pad.center(column: 0, row: 3))
            pump(0.2)
            pattern.tap(5)
            for key in ["4", "3", "2", "1"] { pattern.type(key) }
            expect(["4321"], "a keyboard's digits while the pattern is shown")
            let refused = Screen(size, ",\"cooldownRemaining\":30")
            for key in ["1", "2", "3", "4"] { refused.type(key) }
            refused.slide(1, 3, 9)
            expect([], "a cooldown")
        }
        if CommandLine.arguments.count > 1 {
            let screen = Screen(CGSize(width: 1600, height: 1068), ",\"patternEnabled\":true")
            let pad = screen.pad
            screen.slide([pad.center(of: 1), pad.center(of: 6), CGPoint(x: pad.center(of: 8).x + 34, y: pad.center(of: 8).y - 52)], lift: false)
            screen.picture(CommandLine.arguments[1])
        }
        print("PASS: piano-unlock pin_pad_view_test (taps, lines, a keyboard, an unfinished line, wrong PIN, delete key, cooldown; 1600x1068 and 1068x1600)")
    }
}
