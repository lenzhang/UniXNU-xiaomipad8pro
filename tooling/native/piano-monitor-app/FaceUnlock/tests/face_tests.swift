// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Piano Monitor's face model and view against the real service (face_server.cpp). face_tests SOCKET DIRECTORY [PICTURES]
import AppKit
import SwiftUI

@MainActor var checks = 0
@MainActor var windows: [NSWindow] = []   // a view that goes away ends its recording
@MainActor func check(_ ok: Bool, _ what: String, line: Int = #line) {
  checks += 1
  if !ok { FileHandle.standardError.write(Data("FAIL line \(line): \(what)\n".utf8)); exit(1) }
}
@MainActor func until(_ seconds: Double, _ what: String, line: Int = #line, _ f: () -> Bool) async {
  let end = Date(timeIntervalSinceNow: seconds)
  while !f() {
    check(Date() < end, "in time: \(what)", line: line)
    try? await Task.sleep(for: .milliseconds(10))
  }
}

@main struct Tests {
  @MainActor static func main() async {
    let socket = CommandLine.arguments[1], dir = URL(fileURLWithPath: CommandLine.arguments[2])
    let pictures = CommandLine.arguments.dropFirst(3).first.map { URL(fileURLWithPath: $0) }
    NSApplication.shared.setActivationPolicy(.prohibited)
    func file(_ name: String, _ text: String) { try! Data(text.utf8).write(to: dir.appendingPathComponent(name)) }
    func stored() -> String? { try? String(contentsOf: dir.appendingPathComponent("face.json"), encoding: .utf8) }
    func cameraRuns() -> Bool {
      let runs = (try? String(contentsOf: dir.appendingPathComponent("runs"), encoding: .utf8)) ?? ""
      return runs.split(separator: "\n").contains { kill(pid_t($0.split(separator: " ")[2])!, 0) == 0 }
    }
    let secret = "p\"w\\ \u{1}é密"
    file("password", secret)
    file("scene", "enroll")

    let away = PianoFaceModel(path: dir.appendingPathComponent("nobody").path)
    await away.refresh()
    check(away.status == nil, "no service")
    away.start(); away.record(password: Array("x".utf8))
    await until(2, "no service") { away.problem == PianoFaceModel.text("service") && away.step == .home }
    check(PianoFaceStatus(["ok": true, "pinEnabled": true]) == nil, "a service from before face unlock")

    let model = PianoFaceModel(path: socket)
    await model.refresh()
    check(model.status?.secretSet == false && model.status?.enrolled == false, "nothing set")
    model.start(); model.record(password: Array(secret.utf8))
    await until(3, "a PIN first") { model.problem == PianoFaceModel.text("pin_first") && model.step == .home }
    file("pin", "")
    await model.refresh()
    check(model.status?.secretSet == true, "a PIN")
    shot(model, "1-off")

    model.record(password: Array(secret.utf8))
    check(model.step == .home, "no recording that nobody started")
    model.start(); model.record(password: [])
    check(model.step == .password, "an empty password asks nothing")
    shot(model, "2-password")
    model.record(password: Array("wrong".utf8))
    await until(3, "a wrong password") { model.step == .password && model.problem == PianoFaceModel.text("invalid_macos_password") }
    check(!cameraRuns() && stored() == nil, "a wrong password starts no camera")

    model.record(password: Array(secret.utf8))
    await until(3, "pictures") { model.picture != nil && model.kept >= 1 }
    check(model.picture?.width == 4 && model.picture?.height == 2 && model.look == .good && cameraRuns(), "the camera's picture")
    shot(model, "3-recording")
    model.cancel()
    check(model.step == .home && model.picture == nil, "cancelled")
    await until(2, "the camera goes off with the window") { !cameraRuns() }
    check(stored() == nil, "a cancelled recording stores nothing")

    model.start(); model.record(password: Array(secret.utf8))
    await until(8, "recorded") { model.recorded && model.status?.enrolled == true }
    check(model.status?.ready == true && model.picture == nil && model.step == .home && model.kept == 5, "on")
    let json = stored() ?? ""
    check(json.contains("\"count\": 5") && !json.contains("p\\\"w") && json.utf8.count < 8000, "numbers only")
    shot(model, "4-on")

    file("scene", "two")
    model.start(); model.record(password: Array(secret.utf8))
    await until(6, "somebody else") { model.problem != nil }
    check(model.step == .recording, "it goes on: the first one can come back")
    model.cancel()
    await until(2, "off") { !cameraRuns() }
    file("scene", "broken")
    model.start(); model.record(password: Array(secret.utf8))
    await until(4, "no camera") { model.problem == PianoFaceModel.text("camera") }
    await model.refresh()
    check(model.status?.enrolled == true && stored() == json, "the face from before stays")

    await model.delete()
    check(model.status?.enrolled == false && model.problem == nil && stored() == nil, "deleted")

    for word in ["invalid_macos_password", "pin_first", "camera", "not_seen", "cancelled", "user_changed", "busy", "not_saved", "unauthorized"] {
      check(PianoFaceModel.text(word) != PianoFaceModel.text("?"), "a text for \(word)")
    }
    print("PASS: face_tests (\(checks) checks against the real service with a fake camera)")

    @MainActor func shot(_ model: PianoFaceModel, _ name: String) {
      guard let pictures else { return }
      let host = NSHostingView(rootView: PianoFaceUnlockView(model: model).padding(22).frame(width: 440).fixedSize(horizontal: false, vertical: true)
        .background(Color(nsColor: .windowBackgroundColor)))
      host.frame = NSRect(origin: .zero, size: host.fittingSize)
      let window = NSWindow(contentRect: host.frame, styleMask: [.titled], backing: .buffered, defer: false)
      window.isReleasedWhenClosed = false
      window.contentView = host
      windows.append(window)
      host.layoutSubtreeIfNeeded()
      let image = host.bitmapImageRepForCachingDisplay(in: host.bounds)!
      host.cacheDisplay(in: host.bounds, to: image)
      try! image.representation(using: .png, properties: [:])!.write(to: pictures.appendingPathComponent(name + ".png"))
    }
  }
}
