// SPDX-License-Identifier: GPL-2.0-or-later
import Darwin
import Foundation

public protocol BootTargetProbing: Sendable {
    func availableSystems() throws -> Set<StartupSystem>
}

public struct InstalledBootTargetProbe: BootTargetProbing {
    public init() {}

    static func systems(in mask: UInt32) -> Set<StartupSystem> {
        var systems: Set<StartupSystem> = []
        if mask & 2 != 0 { systems.insert(.android) }
        if mask & 4 != 0 { systems.insert(.macOS) }
        if mask & 8 != 0 { systems.insert(.ubuntu) }
        return systems
    }

    public func availableSystems() throws -> Set<StartupSystem> {
        var mask: UInt32 = 0
        var length = MemoryLayout.size(ofValue: mask)
        guard sysctlbyname("machdep.piano_installed_os", &mask, &length, nil, 0) == 0 else {
            throw BridgeError.diskProbeFailed("Boot inventory unavailable")
        }
        return Self.systems(in: mask)
    }
}

struct PreviewBootTargetProbe: BootTargetProbing {
    func availableSystems() -> Set<StartupSystem> { Set(StartupSystem.allCases) }
}
