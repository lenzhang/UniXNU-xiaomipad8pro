// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation
@testable import StartupDiskCore
import Testing

@Test(arguments: 0..<8)
func usesSharedBootInventory(bits: Int) {
    let mask = UInt32(bits << 1)
    let systems = InstalledBootTargetProbe.systems(in: mask | 0x80000001)
    #expect(systems.contains(.android) == (mask & 2 != 0))
    #expect(systems.contains(.macOS) == (mask & 4 != 0))
    #expect(systems.contains(.ubuntu) == (mask & 8 != 0))
}

@Test func acceptsCompleteUniXNUMenuGrammar() throws {
    let config = #"""
    version = 1
    [boot]
    timeout = +3
    values = [ 0x1000, 0b11,
               # a comment in a multiline array
               { flag = true, key = [1_000, "a#b"] }, ]
    [["entry"]]
    "id" = "macos"
    type = 'xnu'
    path = "Payloads\\ker\u006Eel"
    [entry.chosen]
    bootargs = "args"
    [[entry.variable]]
    value = "test"
    [[entry]]
    type = 'action'
    action = 'android'
    enabled = false
    """#
    let bytes = Data([0xef, 0xbb, 0xbf] + Array(config.replacingOccurrences(of: "\n", with: "\r\n").utf8))
    let entries = try #require(StartupMenuConfig.entries(bytes))
    #expect(entries.count == 2)
    #expect(entries.first?.id == "macos")
    #expect(entries.first?.path == "Payloads\\kernel")
    #expect(entries.last?.enabled == false)
}

@Test func malformedMenusNeverDiscoverConfigTargets() throws {
    let probeable = """
    version = 1
    [[entry]]
    id = "macos"
    type = "xnu"
    path = "Payloads/kernel"
    """
    let invalid = [
        probeable + "\nenabled = false\nenabled = true",
        probeable + "\n" + #""enabled" = "true""#,
        probeable + "\n[[entry]\ntype = 'action'\naction = 'android'",
        probeable + "\n[boot]\nvalues = [1 2]",
        probeable + "\n[boot]\na = { x = 1, x = 2 }",
        probeable + "\n[boot]\nextra.value = true\n[boot.extra]",
        probeable + "\n[boot]\n[boot]",
        probeable + "\n#\u{0000} trailing bytes",
        probeable + "\n" + #"default = "\u0000""#,
        probeable + "\nvalues = " + String(repeating: "[", count: 80) + "0" + String(repeating: "]", count: 80),
        probeable.replacingOccurrences(of: "version = 1", with: "version = 2\nversion = 1"),
        probeable.replacingOccurrences(of: "version = 1", with: #"version = "1""#),
        probeable.replacingOccurrences(of: "version = 1", with: "version = 01"),
        probeable + "\n#" + String(repeating: "x", count: StartupMenuConfig.byteLimit)
    ].map { Data($0.utf8) } + [Data(probeable.utf8) + Data([0xff, 0xfe])]
    for data in invalid {
        #expect(StartupMenuConfig.entries(data) == nil)
    }
}

@Test func fuzzesMalformedMenuBytes() {
    let prefix = Data("version = 1\n[[entry]]\ntype = 'action'\naction = 'android'\n".utf8)
    var state: UInt64 = 0x21bc
    func byte() -> UInt8 {
        state = state &* 6_364_136_223_846_793_005 &+ 1
        return UInt8(truncatingIfNeeded: state >> 32)
    }
    for n in 0..<4000 {
        let suffix = Data((0..<(n % 128)).map { _ in byte() })
        _ = StartupMenuConfig.entries(prefix + suffix)
        #expect(StartupMenuConfig.entries(prefix + Data([0]) + suffix) == nil)
    }
}
