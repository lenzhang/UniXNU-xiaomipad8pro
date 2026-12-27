// SPDX-License-Identifier: BSD-2-Clause-Patent
// status-profile.json5 iokit-level, using Piano's four total-current steps (B12).
enum TorchCommands {
  static let levels: [Int32] = [100, 200, 300, 400]

  static func set(_ service: io_service_t, _ milliamps: Int32) -> kern_return_t {
    pianoTorchSet(service, Int64(milliamps), 0)
  }

  static func toggle(_ service: io_service_t) -> kern_return_t {
    set(service, pianoTorchLevel(service) > 0 ? 0 : -1)
  }
}
