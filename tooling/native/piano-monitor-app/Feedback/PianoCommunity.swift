// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The users' QQ group on the page 帮助与关于. A group fills up: the one built in is replaced by the feedback server's answer
// (GET /v1/community), which is kept, so that a new group needs no new version and the page needs no network.
import CoreImage
import Foundation
import Observation

struct PianoCommunityGroup: Decodable, Equatable {
  let kind, name, number, link: String

  static let builtIn = PianoCommunityGroup(kind: "qq", name: "MacOSonArm", number: "1137270852", link: "https://qm.qq.com/q/c2uFEN0QOA")
  static let key = "community.answer"

  /// The group in the server's answer; nil for anything this app cannot show.
  static func read(_ answer: Data) -> PianoCommunityGroup? {
    struct Answer: Decodable { let group: PianoCommunityGroup }
    guard let group = try? JSONDecoder().decode(Answer.self, from: answer).group, group.kind == "qq",
          (1...20).contains(group.number.utf8.count), group.number.utf8.allSatisfy({ (0x30...0x39).contains($0) }),
          group.link.utf8.count <= 200, group.link.utf8.allSatisfy({ (0x21...0x7e).contains($0) }),   // a longer one makes a code too fine for a phone
          let url = URL(string: group.link), url.scheme == "https", url.host?.isEmpty == false else { return nil }
    return group
  }

  /// The last answer, or the one built in.
  static func known(_ defaults: UserDefaults = .standard) -> PianoCommunityGroup { defaults.data(forKey: key).flatMap(read) ?? builtIn }

  /// The link as a QR code, sharp at any size, with one light module around it. Drawn here: no picture is fetched.
  func code() -> CGImage? {
    guard let filter = CIFilter(name: "CIQRCodeGenerator", parameters: ["inputMessage": Data(link.utf8), "inputCorrectionLevel": "M"]),
          let image = filter.outputImage?.samplingNearest().transformed(by: CGAffineTransform(scaleX: 16, y: 16)) else { return nil }
    return CIContext(options: [.useSoftwareRenderer: true]).createCGImage(image, from: image.extent)
  }
}

@MainActor @Observable
final class PianoCommunityModel {
  private(set) var group: PianoCommunityGroup
  private(set) var code: CGImage?
  @ObservationIgnored private let defaults: UserDefaults
  @ObservationIgnored private let fetch: @Sendable () async -> Data?
  @ObservationIgnored private var asked: ContinuousClock.Instant?

  init(defaults: UserDefaults = .standard, fetch: @escaping @Sendable () async -> Data? = { await PianoFeedbackClient(timeout: 5).community() }) {
    (self.defaults, self.fetch) = (defaults, fetch)
    group = PianoCommunityGroup.known(defaults)
  }

  func draw() { if code == nil { code = group.code() } }

  /// The page was opened. It shows what is known; an answer with another group replaces that, and anything else changes nothing.
  func refresh(now: ContinuousClock.Instant = .now) {
    if let asked, now - asked < .seconds(600) { return }
    asked = now
    Task {
      guard let answer = await fetch(), let new = PianoCommunityGroup.read(answer), new != group else { return }
      defaults.set(answer, forKey: PianoCommunityGroup.key)
      (group, code) = (new, new.code())
    }
  }
}
