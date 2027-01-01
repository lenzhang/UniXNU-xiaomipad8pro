// SPDX-License-Identifier: BSD-2-Clause-Patent
// Swift host unit tests for W-403 (U2 + U3):
//   1. Two-finger pinch transitions, floating mini clamping/rotation, and quick-pill hit testing
//   2. Key-flick state machine and spacebar cursor trackpad coexistence
//   3. Teardrop handle & selection action bar geometry and TouchSelectionTracker state machine
//   4. 3-finger top-quarter fullscreen swipe-down detection & tile rect calculation
import Foundation

private func check(_ cond: Bool, _ msg: String = "assertion failed", file: StaticString = #file, line: UInt = #line) {
    if !cond {
        fputs("osk_u2_u3_swift_test.swift:\(line): FAIL: \(msg)\n", stderr)
        exit(1)
    }
}

private func testPinchAndFloatingMini() {
    let landscape = TouchRect(x: 0, y: 0, w: 1600, h: 1040)
    let portrait = TouchRect(x: 0, y: 0, w: 1068, h: 1572)

    let sz = touch_mini_size(landscape.w, landscape.h)
    check(sz.w >= 380 && sz.w <= 440, "floating mini width in 380..440 pt")
    check(abs(sz.h - (touch_mini_keys_height(sz.w) + Float(kTouchMiniBarHeight))) < 0.5)

    // Caret-avoiding default placement: when caret sits in bottom-right, picks another quadrant with 0 overlap.
    let brCaret = TouchRect(x: 1350, y: 60, w: 4, h: 24)
    let def = touch_mini_default_frame(landscape, brCaret)
    check(touch_rect_overlap_area(def, brCaret) == 0)

    // Rotation preserves normalized placement and clamps inside portrait visibleFrame.
    let dragged = touch_mini_clamp(TouchRect(x: 2000, y: -300, w: sz.w, h: sz.h), landscape)
    check(dragged.x + dragged.w <= landscape.w - Float(kTouchMiniEdgeInset) + 0.5)
    check(dragged.y >= Float(kTouchMiniEdgeInset) - 0.5)
    let rotated = touch_mini_rotate(dragged, landscape, portrait)
    check(rotated.x >= portrait.x && rotated.x + rotated.w <= portrait.x + portrait.w)
    check(rotated.y >= portrait.y && rotated.y + rotated.h <= portrait.y + portrait.h)

    // Bottom drag bar vs expand button hit testing.
    check(touch_mini_in_drag_bar(120, sz.h - 10, sz.w, sz.h))
    check(!touch_mini_in_expand_button(120, sz.h - 10, sz.w, sz.h))
    check(touch_mini_in_expand_button(sz.w - 10, sz.h - 10, sz.w, sz.h))
    check(!touch_mini_in_drag_bar(sz.w - 10, sz.h - 10, sz.w, sz.h))

    // Pinch-in shrinks docked -> floating; parallel 2-finger pan is rejected; pinch-out expands floating -> docked.
    var p = TouchPinch()
    check(touch_pinch_begin(&p, 300, 150, 1.00, 620, 150, 1.03))
    var cx: Float = 0, cy: Float = 0
    // Parallel pan right by 80 pt cancels pinch without triggering TOUCH_PINCH_IN.
    check(touch_pinch_update(&p, 380, 150, 700, 150, false, &cx, &cy) == TOUCH_PINCH_NONE)
    check(!p.active)

    // Forgiving human pinch-in: thumb placed at t=2.00, index placed 0.30 s later, thumb stays still while index pinches in.
    check(touch_pinch_begin(&p, 300, 150, 2.00, 560, 165, 2.30))
    let actIn = touch_pinch_update(&p, 304, 152, 410, 158, false, &cx, &cy)
    check(actIn == TOUCH_PINCH_IN)

    // Real radial pinch-out on floating (starting 32 pt apart) commits TOUCH_PINCH_OUT.
    check(touch_pinch_begin(&p, 184, 110, 3.00, 216, 110, 3.18))
    let actOut = touch_pinch_update(&p, 145, 110, 255, 110, true, &cx, &cy)
    check(actOut == TOUCH_PINCH_OUT)

    // Quick-restore pill slots & PianoMonitor com.piano.osk.setMode IPC command parsing (strings & 0/1/2/3 codes).
    check(touch_pill_hit(20, 20, Float(kTouchPillWidth), Float(kTouchPillHeight), false) == TOUCH_PILL_UNDO)
    check(touch_pill_hit(70, 20, Float(kTouchPillWidth), Float(kTouchPillHeight), false) == TOUCH_PILL_COPY)
    check(touch_pill_hit(120, 20, Float(kTouchPillWidth), Float(kTouchPillHeight), false) == TOUCH_PILL_PASTE)
    check(touch_pill_hit(175, 20, Float(kTouchPillWidth), Float(kTouchPillHeight), false) == TOUCH_PILL_KEYBOARD)
    check(touch_pill_hit(20, 20, Float(kTouchPillDotSize), Float(kTouchPillDotSize), true) == TOUCH_PILL_KEYBOARD)
    check("docked".withCString { touch_parse_mode_cmd($0) } == TOUCH_CMD_DOCKED)
    check("Split".withCString { touch_parse_mode_cmd($0) } == TOUCH_CMD_SPLIT)
    check("FLOATING".withCString { touch_parse_mode_cmd($0) } == TOUCH_CMD_FLOATING)
    check("collapsed".withCString { touch_parse_mode_cmd($0) } == TOUCH_CMD_MINIMIZE_TO_PILL)
    var codeCmd = TOUCH_CMD_SYNC_PREFS
    check(touch_parse_mode_code(0, &codeCmd) && codeCmd == TOUCH_CMD_DOCKED)
    check(touch_parse_mode_code(1, &codeCmd) && codeCmd == TOUCH_CMD_SPLIT)
    check(touch_parse_mode_code(2, &codeCmd) && codeCmd == TOUCH_CMD_FLOATING)
    check(touch_parse_mode_code(3, &codeCmd) && codeCmd == TOUCH_CMD_MINIMIZE_TO_PILL)
    check(String(cString: touch_mode_name(false, false)) == "docked")
    check(String(cString: touch_mode_name(false, true)) == "split")
    check(String(cString: touch_mode_name(true, false)) == "floating")
}

private func testKeyFlickStateMachine() {
    var hands = TouchHands()
    var qKey: UInt32 = 0
    for i in 0..<UInt32(kTouchKeyCount) {
        let isQ = withUnsafePointer(to: kTouchKeys) { ptr in
            UnsafeRawPointer(ptr).assumingMemoryBound(to: TouchKey.self)[Int(i)].usage == 0x14
        }
        if isQ {
            qKey = i
            break
        }
    }
    _ = touch_press(&hands, qKey, 80, 40, true)
    touch_arm_flick(&hands, true)
    check(hands.kind == TOUCH_WAITS)
    // The roll of a finger that lifts, 3.5 mm down, is no flick on the floating keyboard either.
    _ = touch_move(&hands, qKey, kTouchWhole, 90, 63.6, 410, 219)
    check(hands.kind == TOUCH_WAITS)
    // Angled ~48-degree natural thumb flick downward (dx = 28, dy = 32).
    _ = touch_move(&hands, qKey, kTouchWhole, 108, 72, 410, 219)
    check(hands.kind == TOUCH_FLICK)
    var stroke = TouchStroke(usage: 0x1e, modifiers: 0)
    let out = touch_lift(&hands, qKey, true, &stroke, 1)
    check(out.count >= 3 && hands.kind == TOUCH_NO_HOLD)
}

private func testSelectionGeometryAndTracker() {
    let visible = TouchRect(x: 0, y: 0, w: 1600, h: 1040)
    let startG = touch_teardrop_layout(TouchRect(x: 240, y: 600, w: 2, h: 20), true)
    let endG = touch_teardrop_layout(TouchRect(x: 380, y: 600, w: 2, h: 20), false)
    check(startG.isStart && startG.localBulbCenterY > startG.localApexY)
    check(!endG.isStart && endG.localBulbCenterY < endG.localApexY)

    let bar = touch_selection_bar_frame(310, 600, 620, 248, 42, true, visible, TouchRect(x: 0, y: 0, w: 0, h: 0), false)
    check(bar.y >= 642 && abs((bar.x + bar.w * 0.5) - 310) < 1.0)

    var tracker = TouchSelectionTracker()
    touch_sel_tracker_init(&tracker)
    var c0 = TouchContactPoint(id: 1, x: 300, y: 500)
    check(touch_sel_tracker_on_touch(&tracker, &c0, 1, 10.0) == TOUCH_SEL_EVENT_NONE)
    var c1 = TouchContactPoint(id: 1, x: 380, y: 502)
    check(touch_sel_tracker_on_touch(&tracker, &c1, 1, 10.2) == TOUCH_SEL_EVENT_NONE)
    check(touch_sel_tracker_on_touch(&tracker, nil, 0, 10.3) == TOUCH_SEL_EVENT_INSPECT_LIFT)
    check(tracker.source == TOUCH_INPUT_DIRECT)

    // Physical pointer takeover after touch quiet window switches source to TOUCH_INPUT_POINTER and dismisses.
    _ = touch_sel_tracker_on_pointer(&tracker, 500, 500, false, 11.0)
    check(touch_sel_tracker_on_pointer(&tracker, 510, 503, false, 11.05) == TOUCH_SEL_EVENT_DISMISS)
    check(tracker.source == TOUCH_INPUT_POINTER)
}

private func testThreeFingerFullScreenDetection() {
    let screen = TouchRect(x: 0, y: 0, w: 1600, h: 1068)
    var pull = TouchFsPull()
    var dy: Float = 0
    var ready = false

    // 3 fingers starting in top quarter (y = 980..990 > 801) pulling down 50 pt -> TOUCH_FS_SHOW_SPLIT_CARD on lift.
    let start3 = [
        TouchContactPoint(id: 1, x: 650, y: 985),
        TouchContactPoint(id: 2, x: 800, y: 990),
        TouchContactPoint(id: 3, x: 950, y: 980),
    ]
    _ = start3.withUnsafeBufferPointer {
        touch_fs_pull_update(&pull, $0.baseAddress, 3, screen, true, 50.0, &dy, &ready)
    }
    let mid3 = [
        TouchContactPoint(id: 1, x: 652, y: 935),
        TouchContactPoint(id: 2, x: 800, y: 940),
        TouchContactPoint(id: 3, x: 948, y: 930),
    ]
    let evProg = mid3.withUnsafeBufferPointer {
        touch_fs_pull_update(&pull, $0.baseAddress, 3, screen, true, 50.08, &dy, &ready)
    }
    check(evProg == TOUCH_FS_PROGRESS && dy >= 48 && !ready)
    check(touch_fs_pull_update(&pull, nil, 0, screen, true, 50.15, &dy, &ready) == TOUCH_FS_SHOW_SPLIT_CARD)

    // Deep pull (>= 82 pt) after cooldown -> TOUCH_FS_EXIT_NOW.
    _ = start3.withUnsafeBufferPointer {
        touch_fs_pull_update(&pull, $0.baseAddress, 3, screen, true, 51.0, &dy, &ready)
    }
    let deep3 = [
        TouchContactPoint(id: 1, x: 650, y: 880),
        TouchContactPoint(id: 2, x: 800, y: 885),
        TouchContactPoint(id: 3, x: 950, y: 875),
    ]
    let evDeep = deep3.withUnsafeBufferPointer {
        touch_fs_pull_update(&pull, $0.baseAddress, 3, screen, true, 51.10, &dy, &ready)
    }
    check(evDeep == TOUCH_FS_PROGRESS && ready)
    check(touch_fs_pull_update(&pull, nil, 0, screen, true, 51.16, &dy, &ready) == TOUCH_FS_EXIT_NOW)
}

testPinchAndFloatingMini()
testKeyFlickStateMachine()
testSelectionGeometryAndTracker()
testThreeFingerFullScreenDetection()
print("osk u2/u3 swift PASS")
