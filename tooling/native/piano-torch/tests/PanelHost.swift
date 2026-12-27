// SPDX-License-Identifier: GPL-2.0-or-later
// Use the production picker mapping and toggle, without launching the application.
@_cdecl("panel")
public func panel(_ index: Int32) -> Int32 {
  let service = pianoTorchOpen()
  if index < 0 { return TorchCommands.toggle(service) }
  return TorchCommands.set(service, index == 0 ? 0 : TorchCommands.levels[Int(index - 1)])
}
