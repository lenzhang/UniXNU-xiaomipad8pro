// SPDX-License-Identifier: GPL-2.0-or-later
import IOKit
import SwiftUI

// All events and the lifetime of the interest token belong to the main queue.
private final class TorchMonitor: ObservableObject {
  @Published var level: Int32 = -1
  @Published var message = ""
  private var service: io_service_t = 0
  private var port: IONotificationPortRef?
  private var interest: io_object_t = 0

  func open() {
    guard service == 0 else { return }
    service = pianoTorchOpen()
    guard service != 0 else { message = "PianoTorch unavailable"; return }
    guard let port = IONotificationPortCreate(kIOMainPortDefault) else {
      close()
      message = "Cannot observe flashlight"
      return
    }
    self.port = port
    IONotificationPortSetDispatchQueue(port, .main)
    let result = IOServiceAddInterestNotification(port, service, kIOGeneralInterest, { context, _, type, _ in
      guard let context else { return }
      let monitor = Unmanaged<TorchMonitor>.fromOpaque(context).takeUnretainedValue()
      if type == pianoTorchTerminated {
        monitor.close()
        monitor.message = "PianoTorch unavailable"
      } else {
        monitor.refresh()
      }
    }, Unmanaged.passUnretained(self).toOpaque(), &interest)
    guard result == KERN_SUCCESS else {
      close()
      message = "Cannot observe flashlight"
      return
    }
    refresh()
  }

  func close() {
    if interest != 0 { IOObjectRelease(interest); interest = 0 }
    if let port { IONotificationPortDestroy(port); self.port = nil }
    if service != 0 { IOObjectRelease(service); service = 0 }
    level = -1
  }

  deinit { close() }

  private func refresh() {
    level = pianoTorchLevel(service)
    let state = IORegistryEntryCreateCFProperty(service, "piano-torch-state" as CFString, nil, 0)?
      .takeRetainedValue() as? String
    message = level < 0 ? "PianoTorch unavailable" : ""
    if let state, level == 0 && state != "off" && state != "off (asked)" { message = state }
  }

  func send(_ ma: Int32? = nil) {
    let result = ma.map { TorchCommands.set(service, $0) } ?? TorchCommands.toggle(service)
    if result == KERN_SUCCESS { message = "" }
    else if result == kIOReturnNotPrivileged { message = "Only the console user or root can control the flashlight" }
    else { message = String(format: "Flashlight unavailable (%#x)", result) }
  }
}

struct TorchPanel: View {
  @StateObject private var torch = TorchMonitor()

  var body: some View {
    VStack(alignment: .leading, spacing: 4) {
      HStack {
        Button { torch.send() } label: {
          Label("手电筒 / Flashlight", systemImage: torch.level > 0 ? "flashlight.on.fill" : "flashlight.off.fill")
        }
        Spacer()
        Text(torch.level > 0 ? "\(torch.level) mA" : torch.level == 0 ? "Off" : "—").monospacedDigit()
      }
      HStack {
        Button("Off") { torch.send(0) }
        ForEach(TorchCommands.levels, id: \.self) { ma in
          Button("\(ma)") { torch.send(ma) }
            .accessibilityLabel("\(ma) mA")
            .fontWeight(torch.level == ma ? .bold : .regular)
        }
        Text("mA")
      }
      if !torch.message.isEmpty { Text(torch.message).fixedSize(horizontal: false, vertical: true) }
    }
    .font(.caption)
    .disabled(torch.level < 0)
    .onAppear { torch.open() }
    .onDisappear { torch.close() }
  }
}
