// SPDX-License-Identifier: MPL-2.0

import SwiftUI

/// State of the computer list that menu commands change.
@MainActor
@Observable
final class ComputerListState {
    var isConnectingToAddress = false
}

struct ComputerListView: View {
    let computers: ComputerStore
    let windows: SessionWindows
    @Bindable var state: ComputerListState

    @State private var selection: Set<Computer.ID> = []
    @State private var editedComputer: Computer?
    @State private var searchText = ""

    var body: some View {
        List(selection: $selection) {
            if let address = typedAddress {
                Button {
                    connect(to: address)
                } label: {
                    Label("Connect to \(address.text)", systemImage: "arrow.right.circle")
                }
                .buttonStyle(.plain)
                .selectionDisabled()
            }
            ForEach(shownComputers) { computer in
                HStack {
                    VStack(alignment: .leading, spacing: 2) {
                        Text(computer.name)
                            .font(.headline)
                        Text(verbatim: HostAddress(host: computer.address, port: computer.port).text)
                            .foregroundStyle(.secondary)
                    }
                    Spacer()
                    if let lastConnected = computer.lastConnected {
                        Text(lastConnected, format: .relative(presentation: .named))
                            .font(.callout)
                            .foregroundStyle(.secondary)
                            .help("Last connected")
                    }
                }
                .padding(.vertical, 4)
            }
        }
        .searchable(text: $searchText, placement: .toolbar, prompt: "Search or enter an address")
        .onSubmit(of: .search) {
            if shownComputers.isEmpty, let address = typedAddress {
                connect(to: address)
            }
        }
        .contextMenu(forSelectionType: Computer.ID.self) { ids in
            let chosen = computers(withIDs: ids)
            if !chosen.isEmpty {
                Button("Connect") { chosen.forEach(connect) }
                Button("Edit…") { editedComputer = chosen.first }
                    .disabled(chosen.count > 1)
                Button("Duplicate") { chosen.forEach(computers.duplicate) }
                Divider()
                Button("Delete", role: .destructive) { chosen.forEach(computers.remove) }
            }
        } primaryAction: { ids in
            computers(withIDs: ids).forEach(connect)
        }
        .overlay {
            if computers.computers.isEmpty, searchText.isEmpty {
                ContentUnavailableView {
                    Label("No Computers", systemImage: "desktopcomputer")
                } description: {
                    Text("Add a computer by its IP address or host name.")
                } actions: {
                    Button("Add Computer…") { editedComputer = newComputer() }
                    Button("Connect to Address…") { state.isConnectingToAddress = true }
                }
            }
        }
        .toolbar {
            Button("Connect to Address", systemImage: "bolt.horizontal") { state.isConnectingToAddress = true }
            Button("Add Computer", systemImage: "plus") { editedComputer = newComputer() }
            Button("Connect", systemImage: "play.fill") {
                computers(withIDs: selection).forEach(connect)
            }
            .disabled(selection.isEmpty)
        }
        .sheet(item: $editedComputer) { computer in
            ComputerEditor(computer: computer) { computers.save($0) }
        }
        .sheet(isPresented: $state.isConnectingToAddress) {
            ConnectToAddressView(recentAddresses: computers.recentAddresses) { connect(to: $0) }
        }
        .frame(minWidth: 360, minHeight: 280)
    }

    private var shownComputers: [Computer] {
        guard !searchText.isEmpty else { return computers.computers }
        return computers.computers.filter {
            $0.name.localizedStandardContains(searchText) || $0.address.localizedStandardContains(searchText)
        }
    }

    /// The search text as an address, unless it is the address of a saved computer.
    private var typedAddress: HostAddress? {
        guard let address = HostAddress(parsing: searchText),
              !computers.computers.contains(where: { $0.address == address.host && $0.port == address.port })
        else {
            return nil
        }
        return address
    }

    /// The computers with these identities, in list order.
    private func computers(withIDs ids: Set<Computer.ID>) -> [Computer] {
        computers.computers.filter { ids.contains($0.id) }
    }

    private func newComputer() -> Computer {
        Computer(name: "", address: "", port: HostAddress.defaultPort)
    }

    private func connect(to computer: Computer) {
        windows.connect(to: computer, isSaved: true)
    }

    /// Connects without saving the computer, and remembers the address for the next connection.
    private func connect(to address: HostAddress) {
        computers.addRecentAddress(address)
        let computer = Computer(name: address.host, address: address.host, port: address.port)
        windows.connect(to: computer, isSaved: false)
    }
}

/// Connects to an address without adding it to the computer list.
private struct ConnectToAddressView: View {
    let recentAddresses: [String]
    let onConnect: (HostAddress) -> Void

    @State private var text = ""
    @Environment(\.dismiss) private var dismiss

    var body: some View {
        VStack(alignment: .leading, spacing: 12) {
            Text("Connect to Address")
                .font(.headline)
            TextField("Address", text: $text, prompt: Text("IP address or host name, with an optional port"))
                .textFieldStyle(.roundedBorder)
                .onSubmit(connect)
            if !recentAddresses.isEmpty {
                Text("Recent")
                    .font(.subheadline)
                    .foregroundStyle(.secondary)
                ForEach(recentAddresses, id: \.self) { address in
                    Button(address) { text = address }
                        .buttonStyle(.link)
                }
            }
            HStack {
                Spacer()
                Button("Cancel", role: .cancel) { dismiss() }
                    .keyboardShortcut(.cancelAction)
                Button("Connect", action: connect)
                    .keyboardShortcut(.defaultAction)
                    .disabled(HostAddress(parsing: text) == nil)
            }
        }
        .padding(20)
        .frame(width: 400)
    }

    private func connect() {
        guard let address = HostAddress(parsing: text) else { return }
        onConnect(address)
        dismiss()
    }
}

private struct ComputerEditor: View {
    @State var computer: Computer
    let onSave: (Computer) -> Void

    @State private var keyboard: KeyboardSettings
    /// The mapping in the editor sheet, a new one without an existing mapping.
    @State private var editedMapping: EditedMapping?
    @Environment(\.dismiss) private var dismiss

    init(computer: Computer, onSave: @escaping (Computer) -> Void) {
        _computer = State(initialValue: computer)
        _keyboard = State(initialValue: computer.keyboard ?? KeyboardSettings())
        self.onSave = onSave
    }

    /// Names target keys for the host's platform, or for Windows before the first sign-in.
    private var host: Platform {
        computer.platform ?? .windows
    }

    var body: some View {
        VStack(spacing: 0) {
            Form {
                TextField("Address", text: $computer.address, prompt: Text("IP address or host name"))
                TextField("Port", value: $computer.port, format: .number.grouping(.never))
                TextField("Name", text: $computer.name, prompt: Text("Same as the address"))
                Section("Keyboard") {
                    Picker("Key layout", selection: $keyboard.layout) {
                        Text("Automatic").tag(Platform?.none)
                        Text("Mac (Control, Option, Command)").tag(Platform?.some(.mac))
                        Text("Windows (Ctrl, Win, Alt)").tag(Platform?.some(.windows))
                    }
                    Toggle("Convert Mac shortcuts such as Command+C on Windows hosts", isOn: $keyboard.convertsShortcuts)
                        .disabled(keyboard.layout == .windows)
                }
                Section("Key Mappings") {
                    ForEach(keyboard.mappings) { mapping in
                        HStack {
                            Text(mapping.title(host: host))
                            Spacer()
                            Button("Edit…") { editedMapping = EditedMapping(mapping: mapping) }
                            Button("Remove", systemImage: "minus.circle") {
                                keyboard.mappings.removeAll { $0.id == mapping.id }
                            }
                            .labelStyle(.iconOnly)
                            .buttonStyle(.borderless)
                        }
                    }
                    Button("Add Key Mapping…") { editedMapping = EditedMapping(mapping: nil) }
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
        .frame(width: 460)
        .sheet(item: $editedMapping) { edited in
            KeyMappingEditor(mapping: edited.mapping, host: host) { mapping in
                if let index = keyboard.mappings.firstIndex(where: { $0.id == mapping.id }) {
                    keyboard.mappings[index] = mapping
                } else {
                    keyboard.mappings.append(mapping)
                }
            }
        }
    }

    private var address: String {
        computer.address.trimmingCharacters(in: .whitespacesAndNewlines)
    }

    private func save() {
        var saved = computer
        saved.address = address
        saved.keyboard = keyboard
        saved.name = computer.name.trimmingCharacters(in: .whitespacesAndNewlines)
        if saved.name.isEmpty {
            saved.name = address
        }
        onSave(saved)
    }
}

/// The mapping in the key mapping sheet, nil for a new one.
private struct EditedMapping: Identifiable {
    let id = UUID()
    let mapping: KeyMapping?
}
