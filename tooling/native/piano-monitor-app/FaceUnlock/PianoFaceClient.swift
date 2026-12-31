// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Face unlock as Piano Monitor sees it: piano-unlockd owns the camera, the comparison and what is stored (../../piano-unlock/Face/FaceService.h
// has the protocol). This asks for a recording and shows the pictures that come back; it keeps none of them, and writes no file and no log.
import CoreGraphics
import Foundation
import Observation

struct PianoFaceStatus: Equatable, Sendable {
  var secretSet = false   // a PIN or a pattern: without one there is no touch lock screen for a face to open
  var enrolled = false
  var ready = false
  var paused = false

  /// nil: the installed service is from before face unlock, or it did not answer.
  init?(_ reply: [String: Any]?) {
    guard let reply, let enrolled = reply["faceEnrolled"] as? Bool else { return nil }
    self.enrolled = enrolled
    ready = reply["faceReady"] as? Bool ?? false
    paused = reply["facePaused"] as? Bool ?? false
    secretSet = reply["pinEnabled"] as? Bool == true || reply["patternEnabled"] as? Bool == true
  }
}

/// What the camera saw, in the service's words (FaceCore.h's Look).
enum PianoFaceLook: Int, Sendable { case none, tooSmall, tooDark, turned, good }

/// One connection to the service. Closing it ends whatever it asked for, the camera included.
final class PianoFaceConnection: @unchecked Sendable {
  enum Event: @unchecked Sendable {
    case picture(CGImage, PianoFaceLook)
    case kept(Int)
    case another
    case done
    case failed(String)   // the service's word for it; "service" when it is not there
  }
  static let path = "/var/run/piano-unlock.sock"

  private let lock = NSLock()
  private var descriptor: Int32 = -1
  private var closed = false
  private var buffer = Data()

  func close() {
    lock.withLock {
      closed = true
      if descriptor >= 0 { shutdown(descriptor, SHUT_RDWR) }
    }
  }

  /// One request, one answer. Blocks: not for the main thread.
  static func ask(_ command: String, path: String = path) -> [String: Any]? {
    let connection = PianoFaceConnection()
    guard connection.open(path, timeout: 5) else { return nil }
    defer { connection.end() }
    var request = Array("{\"cmd\":\"\(command)\"}\n".utf8)
    return connection.send(&request) ? connection.line() : nil
  }

  /// Records a face. PASSWORD is wiped. EVENTS comes on this thread, which blocks until the recording is over.
  func record(password: inout [UInt8], path: String = path, events: (Event) -> Void) {
    var request = Array("{\"cmd\":\"face_enroll\",\"password\":\"".utf8)
    request.reserveCapacity(request.count + 6 * password.count + 8)   // so that growing leaves no copy behind
    for byte in password {
      switch byte {
      case UInt8(ascii: "\""), UInt8(ascii: "\\"): request += [UInt8(ascii: "\\"), byte]
      case 0..<0x20: request += Array("\\u00".utf8) + [Self.hex[Int(byte >> 4)], Self.hex[Int(byte & 15)]]
      default: request.append(byte)
      }
    }
    request += Array("\"}\n".utf8)
    Self.wipe(&password)
    // Longer than OpenDirectory and the camera's start take; a recording sends pictures all the time.
    guard open(path, timeout: 15) else { Self.wipe(&request); return events(.failed("service")) }
    defer { end() }
    guard send(&request) else { return events(.failed("service")) }
    while let reply = line() {
      switch reply["event"] as? String {
      case "looking": continue
      case "preview":
        guard let count = reply["bytes"] as? Int, let width = reply["width"] as? Int, let height = reply["height"] as? Int,
              width > 0, height > 0, width <= 1024, height <= 1024, count == width * height * 3, let bytes = take(count),
              let image = Self.image(bytes, width, height) else { return events(.failed("service")) }
        events(.picture(image, PianoFaceLook(rawValue: reply["look"] as? Int ?? 0) ?? .none))
      case "kept": events(.kept(reply["count"] as? Int ?? 0))
      case "another": events(.another)
      case "done": return events(.done)
      default: return events(.failed(reply["error"] as? String ?? "service"))
      }
    }
    events(.failed("service"))
  }

  static func wipe(_ bytes: inout [UInt8]) {
    bytes.withUnsafeMutableBytes { if let base = $0.baseAddress { _ = memset_s(base, $0.count, 0, $0.count) } }
    bytes.removeAll()
  }

  private static let hex = Array("0123456789abcdef".utf8)

  private func open(_ path: String, timeout: Int) -> Bool {
    let fd = socket(AF_UNIX, SOCK_STREAM, 0)
    guard fd >= 0 else { return false }
    var one: Int32 = 1
    var limit = timeval(tv_sec: timeout, tv_usec: 0)
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, socklen_t(MemoryLayout<timeval>.size))
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, socklen_t(MemoryLayout<timeval>.size))
    var address = sockaddr_un()
    address.sun_family = sa_family_t(AF_UNIX)
    let fits = withUnsafeMutableBytes(of: &address.sun_path) { room in
      path.withCString { strlcpy(room.baseAddress!.assumingMemoryBound(to: CChar.self), $0, room.count) } < room.count
    }
    let connected = fits && withUnsafePointer(to: &address) {
      $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { connect(fd, $0, socklen_t(MemoryLayout<sockaddr_un>.size)) == 0 }
    }
    let kept = connected && lock.withLock {
      if !closed { descriptor = fd }
      return !closed
    }
    if !kept { Darwin.close(fd) }
    return kept
  }

  private func end() {
    lock.withLock {
      Darwin.close(descriptor)
      descriptor = -1
    }
  }

  private func send(_ request: inout [UInt8]) -> Bool {
    defer { Self.wipe(&request) }
    var sent = 0
    while sent < request.count {
      let n = request.withUnsafeBytes { write(descriptor, $0.baseAddress! + sent, $0.count - sent) }
      if n < 0 && errno == EINTR { continue }
      if n <= 0 { return false }
      sent += n
    }
    return true
  }

  private func fill() -> Bool {
    var chunk = [UInt8](repeating: 0, count: 65536)
    while true {
      let n = read(descriptor, &chunk, chunk.count)
      if n < 0 && errno == EINTR { continue }
      if n <= 0 { return false }
      buffer.append(contentsOf: chunk[..<n])
      return true
    }
  }

  private func take(_ count: Int) -> Data? {
    while buffer.count < count { guard fill() else { return nil } }
    let data = Data(buffer.prefix(count))
    buffer.removeFirst(count)
    return data
  }

  private func line() -> [String: Any]? {
    while true {
      if let end = buffer.firstIndex(of: UInt8(ascii: "\n")) {
        let text = Data(buffer[buffer.startIndex..<end])
        buffer.removeSubrange(buffer.startIndex...end)
        return (try? JSONSerialization.jsonObject(with: text)) as? [String: Any]
      }
      guard buffer.count < 65536, fill() else { return nil }
    }
  }

  private static func image(_ rgb: Data, _ width: Int, _ height: Int) -> CGImage? {
    guard let provider = CGDataProvider(data: rgb as CFData) else { return nil }
    return CGImage(width: width, height: height, bitsPerComponent: 8, bitsPerPixel: 24, bytesPerRow: width * 3, space: CGColorSpaceCreateDeviceRGB(),
                   bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.none.rawValue), provider: provider, decode: nil, shouldInterpolate: true, intent: .defaultIntent)
  }
}

@MainActor @Observable
final class PianoFaceModel {
  enum Step: Equatable { case home, password, recording }

  static let pictures = 5   // FaceCore.h's kEnrollPictures

  private(set) var status: PianoFaceStatus?
  private(set) var step = Step.home
  private(set) var picture: CGImage?
  private(set) var look = PianoFaceLook.none
  private(set) var kept = 0
  private(set) var problem: String?
  private(set) var recorded = false
  @ObservationIgnored private var connection: PianoFaceConnection?
  @ObservationIgnored private let path: String

  @ObservationIgnored private let read: @Sendable () -> PianoFaceStatus?

  init(path: String = PianoFaceConnection.path, read: (@Sendable () -> PianoFaceStatus?)? = nil) {
    self.path = path
    self.read = read ?? { PianoFaceStatus(PianoFaceConnection.ask("status", path: path)) }
  }

  func refresh() async {
    let read = read
    status = await Task.detached { read() }.value
  }

  func start() { (step, problem, recorded) = (.password, nil, false) }

  /// Takes the bytes over; the caller wipes its own.
  func record(password bytes: [UInt8]) {
    guard step == .password else { return }
    guard !bytes.isEmpty else { return }
    let connection = PianoFaceConnection(), path = path
    self.connection = connection
    (step, problem, picture, look, kept) = (.recording, nil, nil, .none, 0)
    var password = bytes
    Thread.detachNewThread { [weak self] in
      connection.record(password: &password, path: path) { event in
        DispatchQueue.main.async { MainActor.assumeIsolated { self?.take(event, from: connection) } }
      }
    }
  }

  /// Also when the window goes: the service turns the camera off when the connection ends.
  func cancel() {
    connection?.close()
    connection = nil
    (step, picture, problem) = (.home, nil, nil)
  }

  func delete() async {
    let path = path
    let reply = await Task.detached { PianoFaceConnection.ask("face_delete", path: path)?["ok"] as? Bool }.value
    recorded = false
    problem = reply == true ? nil : Self.text("service")
    await refresh()
  }

  private func take(_ event: PianoFaceConnection.Event, from source: PianoFaceConnection) {
    guard source === connection else { return }   // cancelled: a late picture is nobody's
    switch event {
    case .picture(let image, let look): (picture, self.look) = (image, look)
    case .kept(let count): (kept, problem) = (count, nil)
    case .another: problem = PianoL10n.s(en: "That looks like somebody else. Only one person in front of the camera, please.", zh: "这看起来是另一个人，请只让一个人面对摄像头。")
    case .done:
      cancel()
      recorded = true
      Task { await refresh() }
    case .failed(let why):
      cancel()
      problem = Self.text(why)
      if why == "invalid_macos_password" { step = .password }
      Task { await refresh() }
    }
  }

  static func text(_ error: String) -> String {
    switch error {
    case "invalid_macos_password": return PianoL10n.s(en: "That is not the Mac password.", zh: "Mac 密码不对。")
    case "pin_first": return PianoL10n.s(en: "Set a PIN or a pattern for this account first.", zh: "请先为这个账户设置 PIN 或手势。")
    case "camera": return PianoL10n.s(en: "The front camera did not start. Close other camera apps and try again.", zh: "前置摄像头没有启动。请关闭其他使用摄像头的应用后再试。")
    case "not_seen": return PianoL10n.s(en: "No clear face in one minute. Nothing was stored.", zh: "一分钟内没有看清面容，没有保存任何内容。")
    case "cancelled": return PianoL10n.s(en: "The screen went off, so the recording stopped. Nothing was stored.", zh: "屏幕关闭，录入已停止，没有保存任何内容。")
    case "user_changed": return PianoL10n.s(en: "The user or the PIN or pattern changed during the recording. Nothing was stored.", zh: "录入过程中切换了用户，或更改了 PIN 或手势，没有保存任何内容。")
    case "busy": return PianoL10n.s(en: "The camera is in use for face unlock. Try again in a moment.", zh: "面容解锁正在使用摄像头，请稍后再试。")
    case "not_saved": return PianoL10n.s(en: "The face could not be stored.", zh: "面容数据没能保存。")
    case "unauthorized": return PianoL10n.s(en: "The unlock service refused this app. Open Piano Monitor from the Applications folder.", zh: "解锁服务拒绝了请求，请从“应用程序”文件夹打开 Piano Monitor。")
    default: return PianoL10n.s(en: "The unlock service did not answer.", zh: "解锁服务没有回应。")
    }
  }
}
