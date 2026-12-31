// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
import Foundation
import Observation

// The self-update (docs/tablet-update.md): what piano-update says when the panel opens, and its install through the power service.
@MainActor @Observable
final class TabletUpdate {
  private(set) var state = UpdateState()
  private(set) var busy = false
  @ObservationIgnored var onChange: (() -> Void)?
  @ObservationIgnored var onRequest: (() -> Void)?   // the button: the panel asks for a confirmation, then calls install()
  @ObservationIgnored private let read: @Sendable () -> UpdateState
  @ObservationIgnored private let send: @Sendable () -> BootFlagReply

  init(read: @escaping @Sendable () -> UpdateState = { UpdateState.read() },
       send: @escaping @Sendable () -> BootFlagReply = { BootFlagClient.update() }) {
    self.read = read
    self.send = send
  }

  func refresh() async {
    let read = self.read
    state = await Task.detached { read() }.value
    onChange?()
  }

  // nil when the tablet is about to restart, else why it is not.
  func install() async -> String? {
    busy = true
    defer { busy = false }
    let send = self.send
    let reply = await Task.detached { send() }.value
    return reply.ok ? nil : reply.error
  }
}
