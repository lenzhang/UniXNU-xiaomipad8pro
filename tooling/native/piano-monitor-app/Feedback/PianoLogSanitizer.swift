// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Origin: GuangYiDing/OPPO-Pad-Mini-macOS-Release c35cf89582a94cb484649b448839ea98672d941d,
// tools/tablet/OPDTouchControl/OPDLogSanitizer.swift.
// Changed: the serial, unit name and Wi-Fi rules are Piano's; the values that name this tablet and its user are replaced
// wherever they stand (PianoIdentity); the vectors are shared with the installer and the inbox (tooling/feedback/pii-vectors.json).
import Darwin
import Foundation
import IOKit
import SystemConfiguration

/// What names this tablet or its user, read once per bundle and replaced as plain words. It never leaves this process.
struct PianoIdentity {
  var words: [(word: String, mask: String)] = []

  /// Names so common in the logs that replacing them would hide what happened and protect no one.
  private static let commonNames: Set<String> = ["piano", "macos", "mac", "root", "admin", "user", "guest", "apple", "xiaomi", "local", "localhost"]

  mutating func add(_ word: String?, _ mask: String) {
    guard let word = word?.trimmingCharacters(in: .whitespacesAndNewlines), !word.isEmpty,
          !Self.commonNames.contains(word.lowercased()) else { return }
    // One or two Latin letters stand in every line; two Chinese characters are a whole name.
    guard word.count >= 3 || (word.count == 2 && !word.allSatisfy(\.isASCII)) else { return }
    words.append((word, mask))
  }

  /// The name piano-computer-name.sh gives ends in four hex digits of the Wi-Fi address; alone, they still name the tablet.
  mutating func addHostName(_ name: String?) {
    guard let name else { return }
    add(name, "<HOST>")
    if let tail = name.range(of: #"(?<=[-( ])[0-9A-Fa-f]{4}(?=\)?$)"#, options: .regularExpression) {
      add(String(name[tail]), "<UNIT>")
    }
  }

  static func current() -> PianoIdentity {
    var id = PianoIdentity()
    let platform = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOPlatformExpertDevice"))
    if platform != 0 {
      for key in ["IOPlatformSerialNumber", "IOPlatformUUID"] {
        id.add(IORegistryEntryCreateCFProperty(platform, key as CFString, kCFAllocatorDefault, 0)?.takeRetainedValue() as? String, "<SERIAL>")
      }
      IOObjectRelease(platform)
    }
    id.addHostName(SCDynamicStoreCopyComputerName(nil, nil) as String?)
    id.addHostName(SCDynamicStoreCopyLocalHostName(nil) as String?)
    // Read the kernel name directly. No name resolution while recording or previewing.
    var host = [CChar](repeating: 0, count: Int(MAXHOSTNAMELEN) + 1)
    if gethostname(&host, host.count - 1) == 0 {
      id.addHostName(String(cString: host).replacingOccurrences(of: ".local", with: ""))
    }
    id.add(NSUserName(), "<user>")
    id.add(NSFullUserName(), "<user>")
    if let store = SCDynamicStoreCreate(nil, "PianoMonitor" as CFString, nil, nil),
       let keys = SCDynamicStoreCopyKeyList(store, "State:/Network/Interface/.*/AirPort" as CFString) as? [String] {
      for key in keys { id.add((SCDynamicStoreCopyValue(store, key as CFString) as? [String: Any])?["SSID_STR"] as? String, "<SSID>") }
    }
    var list: UnsafeMutablePointer<ifaddrs>?
    if getifaddrs(&list) == 0 {
      defer { freeifaddrs(list) }
      for entry in sequence(first: list, next: { $0?.pointee.ifa_next }).compactMap({ $0 }) {
        guard let address = entry.pointee.ifa_addr, address.pointee.sa_family == UInt8(AF_LINK) else { continue }
        let bytes = address.withMemoryRebound(to: sockaddr_dl.self, capacity: 1) { link -> [UInt8] in
          guard link.pointee.sdl_alen == 6 else { return [] }
          let start = MemoryLayout<sockaddr_dl>.offset(of: \.sdl_data)! + Int(link.pointee.sdl_nlen)
          return (0..<6).map { UnsafeRawPointer(link).load(fromByteOffset: start + $0, as: UInt8.self) }
        }
        // With colons the MAC rule has it; drivers and the device tree also print twelve bare digits.
        if bytes.contains(where: { $0 != 0 }) { id.add(bytes.map { String(format: "%02x", $0) }.joined(), "<MAC>") }
      }
    }
    return id
  }
}

struct PianoLogSanitizer {
  private struct Rule {
    let regex: NSRegularExpression
    let template: String
  }

  private let identity: [Rule]

  init(identity: PianoIdentity = PianoIdentity()) {
    // The longest first: a host name before the user's name inside it.
    self.identity = identity.words.sorted { $0.word.count > $1.word.count }.map { word, mask in
      Rule(regex: try! NSRegularExpression(pattern: "(?<![0-9A-Za-z])\(NSRegularExpression.escapedPattern(for: word))(?![0-9A-Za-z])",
                                           options: [.caseInsensitive]),
           template: NSRegularExpression.escapedTemplate(for: mask))
    }
  }

  private static let value = #"("(?:\\[^\r\n]|[^"\\\r\n])*(?:"|(?=[\r\n]|\Z))|'(?:\\[^\r\n]|[^'\\\r\n])*(?:'|(?=[\r\n]|\Z))|"#
  // Unquoted profile values may contain spaces, commas and semicolons. Stop at the next field or line.
  private static let bare = #"(?![ \t])[^\r\n]+?(?=[,; \t][ \t]?(?:[\w.-]+[=:]|(?:ch|channel|rssi)[ \t]+-?\d)|[\r\n]|\Z))"#

  // A pattern that does not compile must stop the program, not drop a privacy rule.
  private static let preIPv6Rules: [Rule] = compile([
    (#"-----BEGIN [A-Z0-9 ]*PRIVATE KEY-----[\s\S]*?(?:-----END [A-Z0-9 ]*PRIVATE KEY-----|\z)"#, "<REDACTED_PRIVATE_KEY>"),
    (#"\b(?:ghp|gho|ghu|ghs|ghr)_[A-Za-z0-9]{20,}\b|\bgithub_pat_[A-Za-z0-9_]{20,}\b"#, "<REDACTED_TOKEN>"),
    (#"(?i)\b((?:Bearer|Authorization:[ \t]*Basic)[ \t]+)[A-Za-z0-9._~\-+/=]+"#, "$1<REDACTED>"),
    (#"\bsk-[A-Za-z0-9_\-]{20,}"#, "<REDACTED_TOKEN>"),
    (#"(?i)(["']?\b(?:psk|passphrase|password|passwd|secret|(?:(?:access|refresh|auth|oauth|id|session)[_-]?)?token|api[_-]?key)\b["']?[ \t]*[=:][ \t]*)"# + value + #"(?!<REDACTED>)"# + bare, "$1<REDACTED>"),
    (#"(?i)(["']?\b(?:ssid|(?<!piano-wifi-)bssid|ssid_str|network name)\b["']?[ \t]*[=:][ \t]*)"# + value + #"(?!<SSID>)"# + bare, "$1<SSID>"),
    // PianoWifi's scan lines, which name the networks only with piano-wifi-bssid=1.
    (#"(\bnetwork \d+: a name )"[^\r\n]*?"(?= \(it does not say its name\)|, bssid|[\r\n]|\Z)"#, "$1<SSID>"),
    (#"(?i)(["']?(?:\b(?:androidboot\.|ro\.(?:boot\.)?)?serial(?:no|[-_ ]?number)?|\bIOPlatformSerialNumber|\bIOPlatformUUID|\bplatform-uuid|\bunique-?chip-?id|\becid|\bmlb(?:sn|-serial-number)?|\bimei\d?|\bmeid|\boaid|\bcrashReporter[ _-]?Key|\bdeviceIdentifierForVendor)\b["']?[ \t]*(?:[=:]|[ \t](?=[0-9a-f]{8,}\b|(?=[a-z0-9]*\d)[a-z0-9]{8,}\b))[ \t]*)"#
      + value + #"<(?!SERIAL)[^>\r\n]*>|(?!<SERIAL>)[^\s,;}]+)"#, "$1<SERIAL>"),
    (#"(?i)(["']?\bapple[ _-]?(?:id|account)\b["']?[ \t]*[=:][ \t]*)"# + value + #"(?!<EMAIL>)(?:\+?\d[\d ().-]{6,}\d|[^\s,;}]+))"#, "$1<EMAIL>"),
    (#"(?i)(["']?\b(?:mac(?:[-_ ]?address)?(?:-wifi\d+)?|wifi-address|bluetooth-address|rom)\b["']?[ \t]*[=:][ \t]*)(?:["'<]?(?:[0-9a-f]{12}|(?:[0-9a-f]{2}[-:]){5}[0-9a-f]{2})["'>]?(?![0-9a-f]))"#, "$1<MAC>"),
    // Only from a word's start: on one endless word (a hex dump) every other start would cost its whole length again.
    (#"(?<![A-Za-z0-9._%+\-])[A-Za-z0-9._%+\-]+@[A-Za-z0-9.\-]+\.[A-Za-z]{2,}"#, "<EMAIL>"),
    // The Windows form first, so that C:/Users/First Last is one name.  // privacy-scan: ok (an example)
    (#"(?i)(\b[A-Z]:[\\/]Users[\\/])[^\\/\r\n<>"']+"#, "$1<user>"),
    // Apple's .ips files write each slash as "\/".
    (#"(?i)(\\?/Users\\?/)(?!Shared(?![A-Za-z0-9._\-])|<user>)[^\\/\s"'<>:,;)]+(?:(?:[ \t]+[^\\/\s"'<>:,;)]+)+(?=\\?/))?"#, "$1<user>"),
    (#"(\\?/home\\?/)(?!<user>)[^\\/\s"'<>:,;)]+"#, "$1<user>"),
    (#"(?i)(\bunit[=:][ \t]*|\bXiaomi[- ]Pad[- ]8[- ]Pro[- ]?\(?|\b(?:piano|Mac(?:Book)?)(?:-| ?\())[0-9a-f]{4}(?![0-9A-Za-z])"#, "$1<UNIT>"),
    // '-' before ':' in the class: ICU reads "[:" as the start of a POSIX class.
    (#"(?<![0-9A-Fa-f:])(?:(?:[0-9A-Fa-f]{2}[-:]){5}[0-9A-Fa-f]{2}|(?:[0-9A-Fa-f]{4}\.){2}[0-9A-Fa-f]{4})(?![0-9A-Fa-f:])"#, "<MAC>"),
  ])

  // inet_pton judges each candidate: a time or a ratio is not an address.
  private static let ipv6Candidate = try! NSRegularExpression(
    pattern: #"(?:(?<![\w:.])|(?<=\w:))(?=[0-9A-Fa-f:.]*:)[0-9A-Fa-f:][0-9A-Fa-f:.]*(?:%[A-Za-z0-9._\-]+)?(?![\w:])"#)

  private static let postIPv6Rules: [Rule] = {
    let octet = #"(?:25[0-5]|2[0-4]\d|1\d\d|[1-9]?\d)"#
    return compile([(#"(?<![\d.vV])(?!127\.0\.0\.1(?!\d))(?!0\.0\.0\.0(?!\d))"# + octet + #"(?:\."# + octet + #"){3}(?!\d|\.\d)"#, "<IP>")])
  }()

  private static func compile(_ rules: [(String, String)]) -> [Rule] {
    rules.map { Rule(regex: try! NSRegularExpression(pattern: $0.0), template: $0.1) }
  }

  private static func apply(_ rules: [Rule], to text: NSMutableString) {
    for rule in rules {
      rule.regex.replaceMatches(in: text, range: NSRange(location: 0, length: text.length), withTemplate: rule.template)
    }
  }

  private static func redactIPv6(_ text: NSMutableString) {
    for match in ipv6Candidate.matches(in: text as String, range: NSRange(location: 0, length: text.length)).reversed() {
      let token = text.substring(with: match.range)
      var address = token
      while address.hasSuffix(".") { address.removeLast() }
      let base = address.split(separator: "%", omittingEmptySubsequences: false).first.map(String.init) ?? address
      var parsed = in6_addr()
      guard base != "::", base != "::1", inet_pton(AF_INET6, base, &parsed) == 1 else { continue }
      text.replaceCharacters(in: match.range, with: "<IPV6>" + token.dropFirst(address.count))
    }
  }

  func sanitize(_ input: String) -> String {
    guard !input.isEmpty else { return input }
    let text = NSMutableString(string: input)
    Self.apply(Self.preIPv6Rules, to: text)
    Self.redactIPv6(text)
    Self.apply(Self.postIPv6Rules, to: text)
    // Match whole addresses before a known username or unit suffix can split an email or IPv6 address.
    Self.apply(identity, to: text)
    return text as String
  }
}
