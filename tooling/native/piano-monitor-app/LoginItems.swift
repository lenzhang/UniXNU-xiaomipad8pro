// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation
import ServiceManagement
import os

enum LoginItems {
  static let commands = ["--run-agent", "--configure-login-items", "--revert-login-items", "--verify-login-items", "--login-status"]
  static let directory = Bundle.main.bundleURL.appendingPathComponent("Contents/Library/LaunchAgents")
  static let main = "main"
  static let mainOptOutKey = "MonitorLaunchAtLoginOptOut"

  static func migratedAgents(available: Set<String>) -> Set<String> {
    let path = "/usr/local/libexec/piano-startup-retired.tsv"
    guard let catalog = try? String(contentsOfFile: path, encoding: .utf8) else { return [] }
    return Set(catalog.split(separator: "\n").compactMap { line in
      let columns = line.split(separator: "\t", maxSplits: 1)
      guard columns.count == 2, columns[0] == "aqua" else { return nil }
      let name = String(columns[1]) + ".plist"
      return available.contains(name) ? nil : name
    })
  }

  static func setMainEnabled(_ enabled: Bool) throws {
    if enabled { try SMAppService.mainApp.register() }
    else { try SMAppService.mainApp.unregister() }
    UserDefaults.standard.set(!enabled, forKey: mainOptOutKey)
  }

  struct Failure: Error, CustomStringConvertible {
    let description: String
    init(_ message: String) { description = message }
  }

  // Journal each operation before and after the SM call. Replaying a partial install must
  // neither acquire a pre-existing item nor undo a later change in System Settings.
  struct Receipt: Codable {
    var configured: Set<String> = []
    var added: Set<String> = []
  }

  static func run(_ command: String, arguments: [String]) throws {
    if command == "--run-agent" {
      // Only execute an exact command declared in this app's sealed plists.
      let jobs = try FileManager.default.contentsOfDirectory(at: directory, includingPropertiesForKeys: nil)
      for job in jobs where job.pathExtension == "plist" {
        let plist = try PropertyListSerialization.propertyList(from: Data(contentsOf: job), format: nil) as? [String: Any]
        if let argv = plist?["ProgramArguments"] as? [String], argv == ["PianoMonitor", command] + arguments,
           let executable = arguments.first, executable.hasPrefix("/") {
          let pointers = arguments.map { strdup($0) } + [nil]
          defer { for pointer in pointers { free(pointer) } }
          execv(executable, pointers)
          throw POSIXError(POSIXErrorCode(rawValue: errno) ?? .EIO)
        }
      }
      throw Failure("unknown session command")
    }
    guard getuid() >= 501 else { throw Failure("requires a login account") }
    let files = try FileManager.default.contentsOfDirectory(atPath: directory.path)
    let available = Set(files.filter { $0.hasSuffix(".plist") }).union([main])
    let desired = Set(arguments)
    guard desired.isSubset(of: available) else { throw Failure("unknown login item") }
    func service(_ name: String) -> SMAppService { name == main ? .mainApp : .agent(plistName: name) }
    let log = Logger(subsystem: Bundle.main.bundleIdentifier ?? "PianoMonitor", category: "LoginItems")
    func status(_ name: String) -> SMAppService.Status {
      let value = service(name).status
      log.log("status \(name, privacy: .public): \(value.rawValue, privacy: .public)")
      return value
    }
    func register(_ name: String) throws {
      do {
        try service(name).register()
        log.log("register \(name, privacy: .public): ok")
      } catch {
        let nsError = error as NSError
        log.error("register \(name, privacy: .public): error \(nsError.domain, privacy: .public) \(nsError.code, privacy: .public)")
        throw error
      }
    }
    if command == "--login-status" {
      for name in available.sorted() { print("\(name) status=\(status(name).rawValue)") }
      return
    }
    let folder = try FileManager.default.url(for: .applicationSupportDirectory, in: .userDomainMask,
                                              appropriateFor: nil, create: true).appendingPathComponent("PianoMonitor")
    try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
    let url = folder.appendingPathComponent("login-items-v1.plist")
    let mainOptOut = UserDefaults.standard.bool(forKey: mainOptOutKey)
    let migrated = migratedAgents(available: available)
    if command == "--verify-login-items" {
      let receipt = try PropertyListDecoder().decode(Receipt.self, from: Data(contentsOf: url))
      guard receipt.configured.subtracting(migrated) == desired else { throw Failure("installed login-item profile differs") }
      for name in desired {
        let current = status(name)
        // The in-app toggle unregisters mainApp. A system-settings opt-out of a
        // bundled agent is represented by requiresApproval.
        let ownerOptOut = name == main && (current == .notRegistered || (mainOptOut && current == .notFound))
        guard current == .enabled || current == .requiresApproval || ownerOptOut else {
          throw Failure("\(name) registration status \(current.rawValue)")
        }
      }
      return
    }
    guard command != "--revert-login-items" || desired.isEmpty else { throw Failure("unexpected revert arguments") }
    try configure(desired, receiptURL: url, removing: command == "--revert-login-items",
                  mainOptOut: mainOptOut, preserving: migrated, status: status, register: register,
                  unregister: { try service($0).unregister() })
    if desired.contains(main) && status(main) == .enabled { print("main-enabled") }
  }

  static func configure(_ desired: Set<String>, receiptURL url: URL, removing: Bool,
                        mainOptOut: Bool = false, preserving: Set<String> = [],
                        status: (String) -> SMAppService.Status, register: (String) throws -> Void,
                        unregister: (String) throws -> Void) throws {
    var receipt = try FileManager.default.fileExists(atPath: url.path)
      ? PropertyListDecoder().decode(Receipt.self, from: Data(contentsOf: url)) : Receipt()
    func save() throws { try PropertyListEncoder().encode(receipt).write(to: url, options: .atomic) }
    // Retain the SM record and ownership receipt for legacy Aqua agents so
    // restoring their sealed definitions can recover the user's approval.
    for name in receipt.configured.union(receipt.added).subtracting(desired).subtracting(preserving).sorted() {
      // A missing BTM record (.notFound) has nothing to unregister, same as .notRegistered.
      if receipt.added.contains(name) {
        let current = status(name)
        if current != .notRegistered && current != .notFound { try unregister(name) }
      }
      receipt.added.remove(name)
      receipt.configured.remove(name)
      try save()
    }
    for name in desired.sorted() {
      let configured = receipt.configured.contains(name)
      let current = status(name)
      // An upgrade can lose a BTM record while the installer journal survives.
      // Leave owner-disabled services alone and repair missing records.
      if configured && current != .notFound { continue }
      if name == main && mainOptOut && (current == .notFound || current == .notRegistered) {
        if !configured {
          receipt.configured.insert(name)
          try save()
        }
        continue
      }
      var final = current
      if current == .notRegistered || current == .notFound {
        receipt.added.insert(name)
        try save()
        do { try register(name) }
        catch {
          let after = status(name)
          if after != .requiresApproval && after != .enabled { throw error }
        }
        final = status(name)
      }
      guard final == .enabled || final == .requiresApproval else {
        throw Failure("\(name) registration status \(final.rawValue)")
      }
      receipt.configured.insert(name)
      try save()
    }
    if removing && receipt.configured.isEmpty && receipt.added.isEmpty {
      if FileManager.default.fileExists(atPath: url.path) { try FileManager.default.removeItem(at: url) }
    } else if !FileManager.default.fileExists(atPath: url.path) {
      try save()  // A deliberately empty initial profile is also a completed installation.
    }
  }
}
