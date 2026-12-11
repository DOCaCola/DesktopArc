// SPDX-License-Identifier: MPL-2.0

import AppKit
import SwiftUI

extension KeyMapping {
    /// For example "Caps Lock → Left Ctrl" or "F13 → Left Win + Shift + S".
    func title(host: Platform) -> String {
        let source = keyName(usage: from, platform: .mac) ?? "Key \(from)"
        let targets = to.map { keyName(usage: $0, platform: host.hostPlatform) ?? "Key \($0)" }
        return "\(source) → \(targets.joined(separator: " + "))"
    }
}

/// Edits one key mapping. The Mac key comes from a key press, and the
/// target from a list, which covers keys that Mac keyboards lack.
struct KeyMappingEditor: View {
    /// Modifiers the target can hold, as left-hand keys.
    private static let targetModifiers: [UInt16] = [0xE0, 0xE1, 0xE2, 0xE3]

    let host: Platform
    let onSave: (KeyMapping) -> Void

    @State private var mapping: KeyMapping
    @State private var source: UInt16?
    @State private var modifiers: Set<UInt16>
    @State private var target: UInt16
    @Environment(\.dismiss) private var dismiss

    init(mapping: KeyMapping?, host: Platform, onSave: @escaping (KeyMapping) -> Void) {
        self.host = host
        self.onSave = onSave
        // A new mapping gets its source from the first key press.
        _mapping = State(initialValue: mapping ?? KeyMapping(from: 0, to: []))
        _source = State(initialValue: mapping?.from)
        _modifiers = State(initialValue: Set(mapping?.to.dropLast() ?? []))
        _target = State(initialValue: mapping?.to.last ?? remapTargetKeys()[0])
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 12) {
            Text("Key Mapping")
                .font(.headline)
            Form {
                LabeledContent("Key on this Mac") {
                    KeyRecorder(title: source.flatMap { keyName(usage: $0, platform: .mac) } ?? "Press a key") {
                        source = $0
                    }
                    .frame(width: 180, height: 24)
                }
                LabeledContent("Sends") {
                    HStack {
                        ForEach(Self.targetModifiers, id: \.self) { modifier in
                            Toggle(modifierTitle(modifier), isOn: modifierBinding(modifier))
                                .toggleStyle(.button)
                        }
                    }
                }
                Picker("Key", selection: $target) {
                    ForEach(remapTargetKeys(), id: \.self) { usage in
                        Text(keyName(usage: usage, platform: host.hostPlatform) ?? "Key \(usage)").tag(usage)
                    }
                }
            }
            HStack {
                Spacer()
                Button("Cancel", role: .cancel) { dismiss() }
                Button("Save") {
                    mapping.from = source!
                    // Modifiers go down first, in a fixed order.
                    mapping.to = Self.targetModifiers.filter(modifiers.contains) + [target]
                    onSave(mapping)
                    dismiss()
                }
                .keyboardShortcut(.defaultAction)
                .disabled(source == nil)
            }
        }
        .padding(20)
        .frame(width: 460)
    }

    /// "Ctrl" or "Control" and so on, from the name of the left-hand key.
    private func modifierTitle(_ usage: UInt16) -> String {
        String(keyName(usage: usage, platform: host.hostPlatform)!.dropFirst("Left ".count))
    }

    private func modifierBinding(_ usage: UInt16) -> Binding<Bool> {
        Binding(
            get: { modifiers.contains(usage) },
            set: { isOn in
                if isOn {
                    modifiers.insert(usage)
                } else {
                    modifiers.remove(usage)
                }
            }
        )
    }
}

/// A field that records the next key the user presses, modifiers included.
private struct KeyRecorder: NSViewRepresentable {
    let title: String
    let onKey: (UInt16) -> Void

    func makeNSView(context: Context) -> KeyRecorderView {
        KeyRecorderView()
    }

    func updateNSView(_ view: KeyRecorderView, context: Context) {
        view.title = title
        view.onKey = onKey
    }
}

private final class KeyRecorderView: NSView {
    var title = "" {
        didSet {
            needsDisplay = true
            setAccessibilityValue(title)
        }
    }
    var onKey: ((UInt16) -> Void)?

    override init(frame: NSRect) {
        super.init(frame: frame)
        setAccessibilityElement(true)
        setAccessibilityRole(.button)
        setAccessibilityLabel("Record Key")
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) is not used")
    }

    override var acceptsFirstResponder: Bool { true }
    override var focusRingMaskBounds: NSRect { bounds }

    override func drawFocusRingMask() {
        NSBezierPath(roundedRect: bounds, xRadius: 5, yRadius: 5).fill()
    }

    override func mouseDown(with event: NSEvent) {
        window?.makeFirstResponder(self)
    }

    override func accessibilityPerformPress() -> Bool {
        window?.makeFirstResponder(self) ?? false
    }

    override func becomeFirstResponder() -> Bool {
        needsDisplay = true
        return true
    }

    override func resignFirstResponder() -> Bool {
        needsDisplay = true
        return true
    }

    override func keyDown(with event: NSEvent) {
        record(event.keyCode)
    }

    /// Command combinations arrive here before keyDown.
    override func performKeyEquivalent(with event: NSEvent) -> Bool {
        guard window?.firstResponder === self else { return false }
        record(event.keyCode)
        return true
    }

    /// A modifier key or Caps Lock alone.
    override func flagsChanged(with event: NSEvent) {
        record(event.keyCode)
    }

    private func record(_ keyCode: UInt16) {
        if let usage = MacKeyboard.usage(forKeyCode: keyCode) {
            onKey?(usage)
        }
    }

    override func draw(_ dirtyRect: NSRect) {
        let isRecording = window?.firstResponder === self
        NSColor.textBackgroundColor.setFill()
        let outline = NSBezierPath(roundedRect: bounds.insetBy(dx: 0.5, dy: 0.5), xRadius: 5, yRadius: 5)
        outline.fill()
        NSColor.separatorColor.setStroke()
        outline.stroke()
        let attributes: [NSAttributedString.Key: Any] = [
            .font: NSFont.systemFont(ofSize: NSFont.systemFontSize),
            .foregroundColor: isRecording ? NSColor.labelColor : NSColor.secondaryLabelColor,
        ]
        let text = NSAttributedString(string: title, attributes: attributes)
        let size = text.size()
        text.draw(at: NSPoint(x: bounds.midX - size.width / 2, y: bounds.midY - size.height / 2))
    }
}
