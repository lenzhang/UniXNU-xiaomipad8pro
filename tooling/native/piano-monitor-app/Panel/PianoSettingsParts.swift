// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The rows of the settings window. A finger needs 44 points: a row has at least 60, and the whole row takes the tap.
import AppKit
import SwiftUI

extension NSWindow {
  /// In front of everything, also of a full screen app and of an app that keeps the focus: macOS may refuse activate().
  @MainActor func pianoComeToFront() {
    collectionBehavior.insert([.moveToActiveSpace, .fullScreenAuxiliary])
    NSApp.activate(ignoringOtherApps: true)
    makeKeyAndOrderFront(nil)
    orderFrontRegardless()
  }
}

/// The answer to a finger comes with the touch, not with the release.
struct PianoPressStyle: ButtonStyle {
  var radius: CGFloat = 14
  func makeBody(configuration: Configuration) -> some View {
    configuration.label
      .overlay(RoundedRectangle(cornerRadius: radius, style: .continuous).fill(Color.primary.opacity(configuration.isPressed ? 0.10 : 0)).allowsHitTesting(false))
  }
}

struct PianoGroup<Content: View>: View {
  var header: String? = nil
  var footer: String? = nil
  @ViewBuilder var content: Content

  var body: some View {
    VStack(alignment: .leading, spacing: 7) {
      if let header {
        Text(header).font(.system(size: 14, weight: .semibold)).foregroundStyle(.secondary).padding(.leading, 16).accessibilityAddTraits(.isHeader)
      }
      VStack(spacing: 0) { content }
        .background(Color.primary.opacity(0.05), in: RoundedRectangle(cornerRadius: 14, style: .continuous))
        .clipShape(RoundedRectangle(cornerRadius: 14, style: .continuous))
      if let footer { PianoNote(text: footer) }
    }
  }
}

/// A sentence beside the rows.
struct PianoNote: View {
  let text: String
  var symbol = "info.circle"
  var color = Color.secondary

  var body: some View {
    Label(text, systemImage: symbol).font(.system(size: 13)).foregroundStyle(color)
      .fixedSize(horizontal: false, vertical: true).padding(.horizontal, 16)
  }
}

struct PianoLine: View {
  var body: some View { Rectangle().fill(Color.primary.opacity(0.10)).frame(height: 1).padding(.leading, 16) }
}

/// Title, one line that says what it does, and what stands at the right.
struct PianoRowLabel<Trailing: View>: View {
  let title: String
  var note: String? = nil
  var minHeight: CGFloat = 64
  @ViewBuilder var trailing: Trailing

  var body: some View {
    HStack(spacing: 16) {
      VStack(alignment: .leading, spacing: 3) {
        Text(title).font(.system(size: 15.5))
        if let note { Text(note).font(.system(size: 13)).foregroundStyle(.secondary) }
      }
      .multilineTextAlignment(.leading)
      .fixedSize(horizontal: false, vertical: true)
      Spacer(minLength: 0)
      trailing
    }
    .padding(.horizontal, 16).padding(.vertical, 8)
    .frame(maxWidth: .infinity, minHeight: minHeight)
    .contentShape(Rectangle())
  }
}

struct PianoSwitchStyle: ToggleStyle {
  func makeBody(configuration: Configuration) -> some View {
    Button { configuration.isOn.toggle() } label: {
      HStack(spacing: 0) {
        configuration.label
        Capsule().fill(configuration.isOn ? Color.accentColor : Color.primary.opacity(0.16)).frame(width: 64, height: 30)
          .overlay(alignment: configuration.isOn ? .trailing : .leading) {
            Capsule().fill(.white).shadow(color: .black.opacity(0.18), radius: 2, y: 1).frame(width: 38, height: 26).padding(2)
          }
          .padding(.trailing, 16)
      }
      .contentShape(Rectangle())
    }
    .buttonStyle(PianoPressStyle())
    .accessibilityRepresentation { Toggle(isOn: configuration.$isOn) { configuration.label } }
  }
}

/// The state it shows is what was read; the tap asks for the other one.
struct PianoSwitchRow: View {
  let id: String
  let title: String
  var note: String? = nil
  let isOn: Bool
  var enabled = true
  let set: (Bool) -> Void

  var body: some View {
    Toggle(isOn: Binding(get: { isOn }, set: set)) { PianoRowLabel(title: title, note: note) { EmptyView() } }
      .toggleStyle(PianoSwitchStyle())
      .accessibilityIdentifier(id)
      .disabled(!enabled).opacity(enabled ? 1 : 0.45)
  }
}

/// One of several, each a row of its own: no menu to open, no small target.
struct PianoChoiceRow: View {
  let id: String
  let title: String
  var note: String? = nil
  let chosen: Bool
  var enabled = true
  let choose: () -> Void

  var body: some View {
    Button(action: choose) {
      PianoRowLabel(title: title, note: note, minHeight: 60) {
        Image(systemName: "checkmark").font(.system(size: 17, weight: .semibold)).foregroundStyle(Color.accentColor).opacity(chosen ? 1 : 0)
      }
    }
    .buttonStyle(PianoPressStyle())
    .accessibilityIdentifier(id)
    .accessibilityAddTraits(chosen ? .isSelected : [])
    .disabled(!enabled).opacity(enabled ? 1 : 0.45)
  }
}

/// It leads somewhere: another page, a window, a dialog, a browser.
struct PianoLinkRow: View {
  let id: String
  let title: String
  var note: String? = nil
  var symbol = "chevron.right"
  let go: () -> Void

  var body: some View {
    Button(action: go) {
      PianoRowLabel(title: title, note: note) {
        Image(systemName: symbol).font(.system(size: 15, weight: .semibold)).foregroundStyle(.tertiary)
      }
    }
    .buttonStyle(PianoPressStyle())
    .accessibilityIdentifier(id)
  }
}

/// A button at the end of a row, or alone.
struct PianoPill: View {
  let id: String
  let title: String
  var primary = false
  var destructive = false
  var enabled = true
  let act: () -> Void

  var body: some View {
    Button(action: act) {
      Text(title).font(.system(size: 15, weight: .medium)).foregroundStyle(primary ? .white : destructive ? .red : .primary)
        .lineLimit(1).fixedSize()
        .padding(.horizontal, 20).frame(minWidth: 72, minHeight: 44)
        .background(primary ? Color.accentColor : Color.primary.opacity(0.09), in: Capsule())
        .contentShape(Capsule())
    }
    .buttonStyle(PianoPressStyle(radius: 22))
    .accessibilityIdentifier(id)
    .disabled(!enabled).opacity(enabled ? 1 : 0.4)
  }
}

/// A picture of the app's own.
struct PianoPicture: View {
  let name: String
  var body: some View {
    if let path = Bundle.main.path(forResource: name, ofType: "png"), let image = NSImage(contentsOfFile: path) {
      Image(nsImage: image).resizable().interpolation(.high).aspectRatio(contentMode: .fit)
    } else {
      Color.primary.opacity(0.08)
    }
  }
}

struct PianoValueRow: View {
  let title: String
  let value: String
  var body: some View {
    HStack { Text(title); Spacer(minLength: 12); Text(value).foregroundStyle(.secondary).monospacedDigit().multilineTextAlignment(.trailing) }
      .font(.system(size: 15)).padding(.horizontal, 16).frame(minHeight: 40).accessibilityElement(children: .combine)
  }
}

extension View {
  /// The box around the one password field of a page, which has the keyboard's focus as long as the page shows. AppKit's own bezel stays 28 pt high.
  func pianoFieldBox() -> some View {
    let shape = RoundedRectangle(cornerRadius: 12, style: .continuous)
    return padding(.horizontal, 14).frame(maxWidth: 420, minHeight: 44, maxHeight: 44)
      .background(Color(nsColor: .textBackgroundColor), in: shape)
      .overlay { shape.strokeBorder(Color.accentColor, lineWidth: 2).allowsHitTesting(false) }
  }
}
