// SPDX-License-Identifier: BSD-2-Clause-Patent
import Foundation
import ServiceManagement

@main struct LoginItemsTests {
  static func main() throws {
    let folder = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
    defer { try? FileManager.default.removeItem(at: folder) }
    let url = folder.appendingPathComponent("receipt")
    var states: [String: SMAppService.Status] = ["prior": .enabled, "blocked": .requiresApproval]
    var calls: [String] = []
    var fail = true
    let wanted: Set<String> = ["agent", "main", "prior", "retry", "blocked"]
    func configure(_ items: Set<String>, removing: Bool = false, preserving: Set<String> = []) throws {
      try LoginItems.configure(items, receiptURL: url, removing: removing, preserving: preserving,
        status: { states[$0] ?? .notRegistered },
        register: { name in
          calls.append("add " + name)
          if name == "retry" && fail { throw LoginItems.Failure("simulated error") }
          states[name] = .enabled
        }, unregister: { name in
          calls.append("remove " + name)
          states[name] = .notRegistered
        })
    }
    do { try configure(wanted); fatalError("accepted failed registration") } catch is LoginItems.Failure {}
    precondition(calls == ["add agent", "add main", "add retry"])
    fail = false
    try configure(wanted)
    precondition(calls == ["add agent", "add main", "add retry", "add retry"])
    calls = []
    states["main"] = .notRegistered  // owner turned off the app
    states["agent"] = .requiresApproval
    try configure(wanted)
    try configure(wanted)
    precondition(calls.isEmpty)
    try configure(wanted.subtracting(["retry"]))
    precondition(calls == ["remove retry"])
    try configure([], removing: true)
    precondition(states["prior"] == .enabled && states["blocked"] == .requiresApproval)
    precondition(states["agent"] == .notRegistered && calls == ["remove retry", "remove agent"])
    precondition(!FileManager.default.fileExists(atPath: url.path))
    try configure([], removing: true)
    precondition(calls.count == 2)
    try configure([])
    precondition(try! PropertyListDecoder().decode(LoginItems.Receipt.self, from: Data(contentsOf: url)).configured.isEmpty)
    // Never-registered service: BTM has no record, so status reads .notFound (not .notRegistered).
    // register() runs exactly once, unregister() never.
    states = ["fresh": .notFound]
    calls = []
    try configure(["fresh"])
    precondition(calls == ["add fresh"] && states["fresh"] == .enabled)
    try configure(["fresh"])
    precondition(calls == ["add fresh"])
    // A registration that fails and leaves the record missing is not rolled back with unregister().
    states = ["missing": .notFound]
    calls = []
    do {
      try LoginItems.configure(["missing"], receiptURL: url, removing: false, status: { states[$0] ?? .notRegistered },
        register: { name in calls.append("add " + name); throw LoginItems.Failure("simulated error") },
        unregister: { name in calls.append("remove " + name) })
      fatalError("accepted failed registration from notFound")
    } catch is LoginItems.Failure {}
    try configure([])
    precondition(calls == ["add missing"] && states["missing"] == .notFound)
    states = ["main": .enabled]
    calls = []
    try configure(["main"])
    states["main"] = .notFound
    try configure(["main"])
    precondition(calls == ["add main"] && states["main"] == .enabled)
    states["main"] = .notFound
    try LoginItems.configure(["main"], receiptURL: url, removing: false, mainOptOut: true,
      status: { states[$0] ?? .notFound }, register: { _ in fatalError("owner opt-out was ignored") },
      unregister: { _ in fatalError("owner opt-out was ignored") })
    let legacy: Set = ["migrated-allowed", "migrated-pending", "migrated-unregistered"]
    try configure(legacy)
    states["migrated-pending"] = .requiresApproval
    states["migrated-unregistered"] = .notRegistered
    calls = []
    try configure([], preserving: legacy)
    try configure([], preserving: legacy)
    let saved = try PropertyListDecoder().decode(LoginItems.Receipt.self, from: Data(contentsOf: url))
    precondition(saved.configured == legacy && saved.added == legacy && calls.isEmpty)
    try configure(legacy)
    precondition(calls.isEmpty && states["migrated-allowed"] == .enabled &&
                 states["migrated-pending"] == .requiresApproval && states["migrated-unregistered"] == .notRegistered)
    print("16 login-item checks passed (including migrated choices and ownership on rollback)")
  }
}
