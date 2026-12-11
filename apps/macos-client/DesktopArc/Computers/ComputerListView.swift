// SPDX-License-Identifier: MPL-2.0

import SwiftUI

/// Default TCP port of a host's direct-mode listener.
private let defaultPort: UInt16 = 40400

struct ComputerListView: View {
    let computers: ComputerStore
    let windows: SessionWindows

    @State private var selection: Computer.ID?
    @State private var editedComputer: Computer?
    @State private var isQuickConnecting = false

    var body: some View {
        List(computers.computers, selection: $selection) { computer in
            VStack(alignment: .leading, spacing: 2) {
                Text(computer.name)
                    .font(.headline)
                Text(verbatim: "\(computer.address):\(computer.port)")
                    .foregroundStyle(.secondary)
            }
            .padding(.vertical, 4)
        }
        .contextMenu(forSelectionType: Computer.ID.self) { ids in
            if let computer = computer(withID: ids.first) {
                Button("Connect") { connect(to: computer) }
                Button("Edit…") { editedComputer = computer }
                Divider()
                Button("Delete", role: .destructive) { computers.remove(computer) }
            }
        } primaryAction: { ids in
            if let computer = computer(withID: ids.first) {
                connect(to: computer)
            }
        }
        .overlay {
            if computers.computers.isEmpty {
                ContentUnavailableView {
                    Label("No Computers", systemImage: "desktopcomputer")
                } description: {
                    Text("Add a computer by its IP address or host name.")
                } actions: {
                    Button("Add Computer…") { editedComputer = newComputer() }
                    Button("Quick Connect…") { isQuickConnecting = true }
                }
            }
        }
        .toolbar {
            Button("Quick Connect", systemImage: "bolt.horizontal") { isQuickConnecting = true }
            Button("Add Computer", systemImage: "plus") { editedComputer = newComputer() }
            Button("Connect", systemImage: "play.fill") {
                if let computer = computer(withID: selection) {
                    connect(to: computer)
                }
            }
            .disabled(selection == nil)
        }
        .sheet(item: $editedComputer) { computer in
            ComputerEditor(computer: computer) { computers.save($0) }
        }
        .sheet(isPresented: $isQuickConnecting) {
            QuickConnectView { computer in
                windows.connect(to: computer, isSaved: false) { computers.save($0) }
            }
        }
        .frame(minWidth: 360, minHeight: 280)
    }

    private func computer(withID id: Computer.ID?) -> Computer? {
        computers.computers.first { $0.id == id }
    }

    private func newComputer() -> Computer {
        Computer(name: "", address: "", port: defaultPort)
    }

    private func connect(to computer: Computer) {
        windows.connect(to: computer, isSaved: true) { computers.save($0) }
    }
}

/// Connects to an address without adding it to the computer list.
private struct QuickConnectView: View {
    let onConnect: (Computer) -> Void

    @State private var address = ""
    @State private var port = defaultPort
    @Environment(\.dismiss) private var dismiss

    var body: some View {
        VStack(spacing: 0) {
            Form {
                TextField("Address", text: $address, prompt: Text("IP address or host name"))
                TextField("Port", value: $port, format: .number.grouping(.never))
            }
            .formStyle(.grouped)
            HStack {
                Spacer()
                Button("Cancel", role: .cancel) { dismiss() }
                    .keyboardShortcut(.cancelAction)
                Button("Connect") {
                    onConnect(Computer(name: trimmedAddress, address: trimmedAddress, port: port))
                    dismiss()
                }
                .keyboardShortcut(.defaultAction)
                .disabled(trimmedAddress.isEmpty)
            }
            .padding()
        }
        .frame(width: 400)
    }

    private var trimmedAddress: String {
        address.trimmingCharacters(in: .whitespacesAndNewlines)
    }
}

private struct ComputerEditor: View {
    @State var computer: Computer
    let onSave: (Computer) -> Void

    @Environment(\.dismiss) private var dismiss

    var body: some View {
        VStack(spacing: 0) {
            Form {
                TextField("Address", text: $computer.address, prompt: Text("IP address or host name"))
                TextField("Port", value: $computer.port, format: .number.grouping(.never))
                TextField("Name", text: $computer.name, prompt: Text("Same as the address"))
                Section("Keyboard") {
                    Picker("Key layout", selection: keyLayout) {
                        Text("Automatic").tag(KeyboardSettings.Layout?.none)
                        Text("Mac (Control, Option, Command)").tag(KeyboardSettings.Layout?.some(.mac))
                        Text("Windows (Ctrl, Win, Alt)").tag(KeyboardSettings.Layout?.some(.windows))
                    }
                    Toggle("Convert Mac shortcuts such as Command+C on Windows hosts", isOn: convertsShortcuts)
                        .disabled(computer.keyboard?.layout != .mac)
                }
            }
            .formStyle(.grouped)
            HStack {
                Spacer()
                Button("Cancel", role: .cancel) { dismiss() }
                    .keyboardShortcut(.cancelAction)
                Button("Save") {
                    save()
                    dismiss()
                }
                .keyboardShortcut(.defaultAction)
                .disabled(address.isEmpty)
            }
            .padding()
        }
        .frame(width: 400)
    }

    private var address: String {
        computer.address.trimmingCharacters(in: .whitespacesAndNewlines)
    }

    /// Automatic leaves the computer without settings, so sessions use the
    /// default profile for the host's platform.
    private var keyLayout: Binding<KeyboardSettings.Layout?> {
        Binding(
            get: { computer.keyboard?.layout },
            set: { layout in
                computer.keyboard = layout.map {
                    KeyboardSettings(layout: $0, convertsShortcuts: computer.keyboard?.convertsShortcuts ?? true)
                }
            }
        )
    }

    /// Automatic converts shortcuts on Windows hosts.
    private var convertsShortcuts: Binding<Bool> {
        Binding(
            get: { computer.keyboard?.convertsShortcuts ?? true },
            set: { computer.keyboard?.convertsShortcuts = $0 }
        )
    }

    private func save() {
        var saved = computer
        saved.address = address
        saved.name = computer.name.trimmingCharacters(in: .whitespacesAndNewlines)
        if saved.name.isEmpty {
            saved.name = address
        }
        onSave(saved)
    }
}
