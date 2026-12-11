// SPDX-License-Identifier: MPL-2.0

import AppKit
import SwiftUI

/// For example "Left Win + Shift + S", from HID usages of the host's keyboard.
func combinationTitle(_ usages: [UInt16], host: Platform) -> String {
    usages.map { keyName(usage: $0, platform: host.hostPlatform) ?? "Key \($0)" }.joined(separator: " + ")
}

extension KeyMapping {
    /// For example "Caps Lock → Left Ctrl" or "F13 → Left Win + Shift + S".
    func title(host: Platform) -> String {
        let source = keyName(usage: from, platform: .mac) ?? "Key \(from)"
        return "\(source) → \(combinationTitle(to, host: host))"
    }
}

/// Modifier toggles and a key list that edit a key combination of the host,
/// modifiers first in a fixed order and the key last.
struct KeyCombinationFields: View {
    /// Modifiers the combination can hold, as left-hand keys.
    static let modifiers: [UInt16] = [0xE0, 0xE1, 0xE2, 0xE3]

    @Binding var combination: [UInt16]
    let host: Platform

    var body: some View {
        HStack {
            ForEach(Self.modifiers, id: \.self) { modifier in
                Toggle(modifierTitle(modifier), isOn: modifierBinding(modifier))
                    .toggleStyle(.button)
            }
            Picker("Key", selection: key) {
                ForEach(remapTargetKeys(), id: \.self) { usage in
                    Text(keyName(usage: usage, platform: host.hostPlatform) ?? "Key \(usage)").tag(usage)
                }
            }
            .labelsHidden()
            .frame(width: 140)
        }
    }

    /// "Ctrl" or "Control" and so on, from the name of the left-hand key.
    private func modifierTitle(_ usage: UInt16) -> String {
        String(keyName(usage: usage, platform: host.hostPlatform)!.dropFirst("Left ".count))
    }

    private var key: Binding<UInt16> {
        Binding(
            get: { combination.last! },
            set: { combination = combination.dropLast() + [$0] }
        )
    }

    private func modifierBinding(_ usage: UInt16) -> Binding<Bool> {
        Binding(
            get: { combination.dropLast().contains(usage) },
            set: { isOn in
                var modifiers = Set(combination.dropLast())
                if isOn {
                    modifiers.insert(usage)
                } else {
                    modifiers.remove(usage)
                }
                // Modifiers go down first, in a fixed order.
                combination = Self.modifiers.filter(modifiers.contains) + [combination.last!]
            }
        )
    }
}

/// Edits one key mapping. The Mac key comes from a key press, and the
/// target from a list, which covers keys that Mac keyboards lack.
struct KeyMappingEditor: View {
    let host: Platform
    let onSave: (KeyMapping) -> Void

    @State private var mapping: KeyMapping
    @State private var source: UInt16?
    @State private var target: [UInt16]
    @Environment(\.dismiss) private var dismiss

    init(mapping: KeyMapping?, host: Platform, onSave: @escaping (KeyMapping) -> Void) {
        self.host = host
        self.onSave = onSave
        // A new mapping gets its source from the first key press.
        _mapping = State(initialValue: mapping ?? KeyMapping(from: 0, to: []))
        _source = State(initialValue: mapping?.from)
        _target = State(initialValue: mapping?.to ?? [remapTargetKeys()[0]])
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
                    KeyCombinationFields(combination: $target, host: host)
                }
            }
            HStack {
                Spacer()
                Button("Cancel", role: .cancel) { dismiss() }
                Button("Save") {
                    mapping.from = source!
                    mapping.to = target
                    onSave(mapping)
                    dismiss()
                }
                .keyboardShortcut(.defaultAction)
                .disabled(source == nil)
            }
        }
        .padding(20)
        .frame(width: 560)
    }
}

/// Edits a Send Keys entry of the user, its title and the key combinations
/// it sends in order.
struct CustomSendKeysEditor: View {
    /// A combination in the editor, identified while steps are added and removed.
    private struct Step: Identifiable {
        let id = UUID()
        var combination: [UInt16]
    }

    let host: Platform
    /// Shortcuts of the computer's other entries.
    let takenShortcuts: Set<String>
    let onSave: (CustomSendKeys) -> Void

    @State private var entry: CustomSendKeys
    @State private var steps: [Step]
    @Environment(\.dismiss) private var dismiss

    init(entry: CustomSendKeys?, host: Platform, takenShortcuts: Set<String>, onSave: @escaping (CustomSendKeys) -> Void) {
        self.host = host
        self.takenShortcuts = takenShortcuts
        self.onSave = onSave
        let entry = entry ?? CustomSendKeys(title: "", steps: [[remapTargetKeys()[0]]])
        _entry = State(initialValue: entry)
        _steps = State(initialValue: entry.steps.map { Step(combination: $0) })
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 12) {
            Text("Send Keys Entry")
                .font(.headline)
            Form {
                TextField("Title", text: $entry.title)
                Picker("Shortcut", selection: $entry.shortcut) {
                    Text("None").tag(String?.none)
                    ForEach(CustomSendKeys.shortcutKeys, id: \.self) { key in
                        Text("⌃⌥⌘\(key)").tag(String?.some(key))
                            .selectionDisabled(takenShortcuts.contains(key))
                    }
                }
                .help("Runs the entry during sessions while DesktopArc shortcuts are turned on in Settings")
                Section("Sends in order") {
                    ForEach($steps) { $step in
                        HStack {
                            KeyCombinationFields(combination: $step.combination, host: host)
                            Button("Remove", systemImage: "minus.circle") {
                                steps.removeAll { $0.id == step.id }
                            }
                            .labelStyle(.iconOnly)
                            .buttonStyle(.borderless)
                            .disabled(steps.count == 1)
                        }
                    }
                    Button("Add Key Combination") {
                        steps.append(Step(combination: [remapTargetKeys()[0]]))
                    }
                }
            }
            .formStyle(.grouped)
            HStack {
                Spacer()
                Button("Cancel", role: .cancel) { dismiss() }
                Button("Save") {
                    entry.title = title
                    entry.steps = steps.map(\.combination)
                    onSave(entry)
                    dismiss()
                }
                .keyboardShortcut(.defaultAction)
                .disabled(title.isEmpty)
            }
        }
        .padding(20)
        .frame(width: 600)
    }

    private var title: String {
        entry.title.trimmingCharacters(in: .whitespaces)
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
