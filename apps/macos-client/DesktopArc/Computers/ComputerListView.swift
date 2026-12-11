// SPDX-License-Identifier: MPL-2.0

import SwiftUI

/// Default TCP port of a host's direct-mode listener.
private let defaultPort: UInt16 = 40400

struct ComputerListView: View {
    let computers: ComputerStore
    let windows: SessionWindows

    @State private var selection: Computer.ID?
    @State private var editedComputer: Computer?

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
                }
            }
        }
        .toolbar {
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
        .frame(minWidth: 360, minHeight: 280)
    }

    private func computer(withID id: Computer.ID?) -> Computer? {
        computers.computers.first { $0.id == id }
    }

    private func newComputer() -> Computer {
        Computer(name: "", address: "", port: defaultPort, userName: "")
    }

    private func connect(to computer: Computer) {
        windows.connect(to: computer) { userName in
            var signedIn = computer
            signedIn.userName = userName
            computers.save(signedIn)
        }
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
