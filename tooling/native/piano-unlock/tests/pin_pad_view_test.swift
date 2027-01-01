// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The real lock screen view with a pointer on its PIN pad: what reaches the PIN check when it taps, slides and does both.
// pin_pad_view_test [PICTURE.png]            also writes the pad with a half drawn line there
// pin_pad_view_test password [PICTURE.png]   the password page alone: its parts are clear of the keyboard; a picture of each size
import AppKit
import SwiftUI

@main @MainActor
struct PianoPinPadViewTest {
    static var checked: [String] = []
    static var keyboard = (active: false, there: false, hardware: false)   // what piano-unlockd answers
    static var asked: [Bool] = []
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
                onSetOskVisible: { wanted, done in asked.append(wanted); done(keyboard.active, keyboard.there, keyboard.hardware) })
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

        func picture(_ path: String) { shoot(window, path) }
    }

    static func shoot(_ window: NSWindow, _ path: String) {
        // This window as the window server composes it: cacheDisplay leaves the glass and the blur out
        typealias Capture = @convention(c) (CGRect, UInt32, UInt32, UInt32) -> Unmanaged<CGImage>?
        let capture = unsafeBitCast(dlsym(UnsafeMutableRawPointer(bitPattern: -2), "CGWindowListCreateImage"), to: Capture.self)
        pump(0.1)
        guard let image = capture(.null, 1 << 3, UInt32(window.windowNumber), 1)?.takeRetainedValue() else { fatalError("no picture") }
        try! NSBitmapImageRep(cgImage: image).representation(using: .png, properties: [:])!.write(to: URL(fileURLWithPath: path))
    }

    static func expect(_ want: [String], _ what: String) {
        guard checked == want else { fputs("FAIL: \(what): \(checked.count) checks, wanted \(want.count)\n", stderr); exit(1) }
        checked = []
    }
    // The page's own keyboard is the reserve for the system password: there while PianoTouchKeyboard is not, and never beside a real one.
    static func testReserve() {
        var here: [Bool] = []
        let model = PianoUnlockStatusModel.parse(json: "{\"username\":\"macos\",\"pinEnabled\":true,\"pinLength\":4,\"forceNativePassword\":true}")
        let view = PianoFirstTouchHostingView(rootView: PianoUnlockRootView(
            initialStatus: model, onVerifyPin: { _, _ in }, onVerifyPattern: { _, _ in }, onVerifyNative: { _, _, _ in },
            onUpdatePrefs: { _, _, _ in }, onFetchStatus: { _ in },
            onSetOskVisible: { wanted, done in here.append(wanted); done(keyboard.active, keyboard.there, keyboard.hardware) }))
        let window = NSWindow(contentRect: CGRect(x: -20000, y: -20000, width: 1600, height: 1068), styleMask: [.borderless], backing: .buffered, defer: false)
        window.isReleasedWhenClosed = false
        window.contentView = view
        window.orderBack(nil)
        func reserve() -> Bool {
            func find(_ node: AnyObject) -> Bool {
                if node.accessibilityLabel?() == "空格" { return true }
                return (node.accessibilityChildren?() ?? []).contains { find($0 as AnyObject) }
            }
            return find(view)
        }
        func wait(_ want: Bool, _ what: String) {
            let end = Date(timeIntervalSinceNow: 3)
            while reserve() != want && Date() < end { pump(0.05) }
            guard reserve() == want else { fputs("FAIL: the page's own keyboard: \(what)\n", stderr); exit(1) }
        }
        for (state, want, what) in [((false, false, false), true, "PianoTouchKeyboard is missing"), ((true, true, false), false, "it starts later"),
                                    ((false, false, false), true, "it dies"), ((false, true, true), false, "a real keyboard comes"),
                                    ((false, false, true), false, "a real keyboard and no PianoTouchKeyboard")] {
            keyboard = state
            pump(1.2)
            wait(want, what)
        }
        guard here.count > 4 && !here.contains(false) else { fputs("FAIL: the password page asks for a keyboard, again and again\n", stderr); exit(1) }
        keyboard = (false, false, false)
        window.contentView = nil
    }

    // LockCover.h's picture of the page: a tap, a line and a key do nothing, it asks piano-unlockd nothing, and its clock moves when told.
    static func testLockCover() {
        let size = CGSize(width: 1600, height: 1068)
        let view = PianoCreateLockCover("{\"username\":\"macos\",\"pinEnabled\":true,\"pinLength\":4}").takeRetainedValue()
        let window = KeyableWindow(contentRect: CGRect(origin: CGPoint(x: -20000, y: -20000), size: size), styleMask: [.borderless], backing: .buffered, defer: false)
        window.isReleasedWhenClosed = false
        window.contentView = view
        window.orderBack(nil)
        pump(0.3)
        for x in stride(from: 50.0, to: size.width, by: 100) { for y in stride(from: 50.0, to: size.height, by: 100) {
            guard view.hitTest(CGPoint(x: x, y: y)) == nil else { fputs("FAIL: the cover takes a touch\n", stderr); exit(1) }
        } }
        func texts(_ node: AnyObject) -> [String] {
            [(node.accessibilityValue?() as Any?) as? String ?? "", node.accessibilityLabel?() ?? ""].filter { !$0.isEmpty }
                + (node.accessibilityChildren?() ?? []).flatMap { texts($0 as AnyObject) }
        }
        NotificationCenter.default.post(name: Notification.Name("PianoLockCoverClock"), object: nil)
        pump(0.1)
        let format = DateFormatter()
        format.dateFormat = "HH:mm"
        let now = [Date(), Date(timeIntervalSinceNow: -60)].map(format.string(from:))
        guard texts(view).contains(where: now.contains) else { fputs("FAIL: the cover's clock: \(texts(view))\n", stderr); exit(1) }
        if CommandLine.arguments.count > 1 { shoot(window, CommandLine.arguments[1] + ".cover.png") }
        window.contentView = nil
    }

    // The PIN page's clock is where it was before macOS's Dynamic Island; with the island it is lower only at the largest text in portrait.
    static func testClockPlace() {
        func clockTop(_ size: CGSize, _ island: Bool) -> CGFloat {
            piano_island_host_shown = island
            defer { piano_island_host_shown = false }
            let model = PianoUnlockStatusModel.parse(json: "{\"username\":\"macos\",\"pinEnabled\":true,\"pinLength\":4}")
            let view = PianoFirstTouchHostingView(rootView: PianoUnlockRootView(
                initialStatus: model, onVerifyPin: { _, _ in }, onVerifyPattern: { _, _ in }, onVerifyNative: { _, _, _ in },
                onUpdatePrefs: { _, _, _ in }, onFetchStatus: { _ in }, onSetOskVisible: { _, done in done(false, false, false) }))
            let window = KeyableWindow(contentRect: CGRect(origin: CGPoint(x: -20000, y: -20000), size: size), styleMask: [.borderless], backing: .buffered, defer: false)
            window.isReleasedWhenClosed = false
            window.contentView = view
            window.orderBack(nil)
            pump(0.3)
            defer { window.contentView = nil }
            func nodes(_ node: AnyObject) -> [AnyObject] { [node] + (node.accessibilityChildren?() ?? []).flatMap { nodes($0 as AnyObject) } }
            func words(_ node: AnyObject) -> String { (node.accessibilityLabel?() ?? "") + ((node.accessibilityValue?() as Any?) as? String ?? "") }
            guard let date = nodes(view).first(where: { words($0).contains("月") && words($0).contains("日") }) else {
                fputs("FAIL: no date on the PIN page at \(size)\n", stderr); exit(1)
            }
            return size.height - window.convertFromScreen(date.accessibilityFrame!()).maxY
        }
        for (size, before, moved) in [(CGSize(width: 854, height: 1280), 76.8, 11.2), (CGSize(width: 1068, height: 1600), 96, 0), (CGSize(width: 1600, height: 1068), nil, 0)] as [(CGSize, CGFloat?, CGFloat)] {
            let without = clockTop(size, false), with = clockTop(size, true)
            guard abs(with - without - moved) <= 1, before.map({ abs(without - $0) <= 2 }) ?? true else {
                fputs("FAIL: the PIN page's clock at \(Int(size.width))x\(Int(size.height)): \(without) points down, \(with) with the island\n", stderr); exit(1)
            }
        }
    }

    // The password page: clock, field and the way back are whole, between the strip of macOS's Dynamic Island (45 points) and
    // PianoTouchKeyboard across the bottom; also with a message, and with the page's own keyboard opened beside it (W-489).
    static func testPasswordPlace(_ size: CGSize, _ picture: String?) {
        let model = PianoUnlockStatusModel.parse(json: "{\"username\":\"macos\",\"pinEnabled\":true,\"pinLength\":4,\"oskAvailable\":true}")
        var answer: ((Bool, String?, UInt32, UInt32, UInt32, Bool) -> Void)?
        keyboard = (true, true, false)
        let view = PianoFirstTouchHostingView(rootView: PianoUnlockRootView(
            initialStatus: model, onVerifyPin: { _, _ in }, onVerifyPattern: { _, _ in }, onVerifyNative: { _, _, done in answer = done },
            onUpdatePrefs: { _, _, _ in }, onFetchStatus: { _ in },
            onSetOskVisible: { _, done in done(keyboard.active, keyboard.there, keyboard.hardware) }))
        view.appearance = NSAppearance(named: .darkAqua)
        let window = KeyableWindow(contentRect: CGRect(origin: CGPoint(x: -20000, y: -20000), size: size), styleMask: [.borderless], backing: .buffered, defer: false)
        window.isReleasedWhenClosed = false
        window.contentView = view
        window.orderBack(nil)
        pump(0.3)
        func nodes(_ node: AnyObject) -> [AnyObject] { [node] + (node.accessibilityChildren?() ?? []).flatMap { nodes($0 as AnyObject) } }
        func words(_ node: AnyObject) -> String {
            let read = NSSelectorFromString("accessibilityValue")
            let value = node.responds(to: read) ? node.perform(read)?.takeUnretainedValue() : nil
            return (node.accessibilityLabel?() ?? "") + (value as? String ?? "")
        }
        func find(_ what: String, _ matches: (String) -> Bool) -> AnyObject {
            guard let found = nodes(view).first(where: { matches(words($0)) }) else {
                fputs("FAIL: no \(what) on the password page at \(size): \(nodes(view).map(words))\n", stderr); exit(1)
            }
            return found
        }
        func isClock(_ text: String) -> Bool { text.range(of: "^[0-9]{2}:[0-9]{2}$", options: .regularExpression) != nil }
        func field() -> NSSecureTextField {
            func look(_ v: NSView) -> NSSecureTextField? { (v as? NSSecureTextField) ?? v.subviews.lazy.compactMap(look).first }
            guard let found = look(view) else { fputs("FAIL: no password field at \(size)\n", stderr); exit(1) }
            return found
        }
        _ = find("way in", { $0.contains("使用系统密码") }).accessibilityPerformPress?()
        pump(0.5)
        let free = (top: CGFloat(45), bottom: size.height - CGFloat(touch_height(Float(size.width), Float(size.height))))
        func check(_ when: String) {
            let places = [("date", find("date", { $0.contains("月") && $0.contains("日") }).accessibilityFrame!()), ("clock", find("clock", isClock).accessibilityFrame!()),
                          ("way back", find("way back", { $0.contains("返回 PIN") }).accessibilityFrame!()),
                          ("field", window.convertToScreen(field().convert(field().bounds, to: nil)))]
            var last = free.top
            for (name, frame) in [places[0], places[1], places[3], places[2]] {
                let at = window.convertFromScreen(frame), top = size.height - at.maxY, bottom = size.height - at.minY
                guard top >= last && bottom <= free.bottom && at.minX >= 0 && at.maxX <= size.width else {
                    fputs("FAIL: \(when), \(Int(size.width))x\(Int(size.height)): the \(name) is \(Int(top)) to \(Int(bottom)) points down, free are \(Int(last)) to \(Int(free.bottom))\n", stderr)
                    exit(1)
                }
                last = bottom
            }
        }
        check("the keyboard is up")
        if let picture { shoot(window, picture) }
        _ = find("keyboard button", { $0.lowercased().contains("keyboard") || $0.contains("键盘") }).accessibilityPerformPress?()
        pump(0.3)
        _ = find("the page's own keyboard", { $0 == "空格" })
        check("the page's own keyboard as well")
        field().stringValue = "x"
        NotificationCenter.default.post(name: NSControl.textDidChangeNotification, object: field())
        field().delegate?.controlTextDidChange?(Notification(name: NSControl.textDidChangeNotification, object: field()))
        pump(0.1)
        _ = find("return key", { $0.lowercased().hasPrefix("return") }).accessibilityPerformPress?()
        pump(0.1)
        guard let answer else { fputs("FAIL: the password was not sent\n", stderr); exit(1) }
        answer(false, "wrong", 1, 0, 0, false)
        pump(0.7)
        check("a wrong password")
        keyboard = (false, false, false)
        window.contentView = nil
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
        if CommandLine.arguments.count > 1 && CommandLine.arguments[1] == "password" {
            for size in [CGSize(width: 1600, height: 1068), CGSize(width: 1068, height: 1600)] {
                testPasswordPlace(size, CommandLine.arguments.count > 2 ? CommandLine.arguments[2] + ".password-\(Int(size.width)).png" : nil)
            }
            testClockPlace()
            print("PASS: piano-unlock pin_pad_view_test password (clock, field and way back above the keyboard; 1600x1068 and 1068x1600; the PIN page's clock without and with the island)")
            return
        }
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
        guard !asked.isEmpty && !asked.contains(true) else { fputs("FAIL: the PIN page asks for no keyboard\n", stderr); exit(1) }
        testReserve()
        testLockCover()
        if CommandLine.arguments.count > 1 {
            let screen = Screen(CGSize(width: 1600, height: 1068), ",\"patternEnabled\":true")
            let pad = screen.pad
            screen.slide([pad.center(of: 1), pad.center(of: 6), CGPoint(x: pad.center(of: 8).x + 34, y: pad.center(of: 8).y - 52)], lift: false)
            screen.picture(CommandLine.arguments[1])
        }
        print("PASS: piano-unlock pin_pad_view_test (taps, lines, a keyboard, an unfinished line, wrong PIN, delete key, cooldown, its own keyboard in reserve; 1600x1068 and 1068x1600)")
    }
}
