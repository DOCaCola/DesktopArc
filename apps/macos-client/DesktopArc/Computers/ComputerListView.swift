// SPDX-License-Identifier: MPL-2.0

import SwiftUI

/// State of the computer list that menu commands change.
@MainActor
@Observable
final class ComputerListState {
    var isConnectingToAddress = false
}

/// A row of the computer list. Nearby hosts go by their names, which are
/// unique on the local network.
private enum ListItem: Hashable {
    case saved(Computer.ID)
    case nearby(String)
}

struct ComputerListView: View {
    let computers: ComputerStore
    let nearby: NearbyComputers
    let windows: SessionWindows
    @Bindable var state: ComputerListState

    @State private var selection: Set<ListItem> = []
    @State private var filter: ComputerFilter? = .all
    @State private var editedComputer: Computer?
    @State private var searchText = ""
    @AppStorage(AppSettings.showsNearbyComputers) private var showsNearbyComputers = true
    @AppStorage("computerSort") private var sort = ComputerSort.name

    var body: some View {
        NavigationSplitView {
            sidebar
        } detail: {
            computerList
        }
        .onChange(of: showsNearbyComputers, initial: true) { _, shows in
            if shows {
                nearby.start()
            } else {
                nearby.stop()
                if filter == .nearby {
                    filter = .all
                }
            }
        }
        .onDisappear {
            nearby.stop()
        }
        .onChange(of: tagTree) {
            // A selected tag that no computer carries anymore leaves the sidebar.
            if case .tag(let path) = filter, !Self.contains(path, in: tagTree) {
                filter = .all
            }
        }
        .sheet(item: $editedComputer) { computer in
            ComputerEditor(computer: computer) { computers.save($0) }
        }
        .sheet(isPresented: $state.isConnectingToAddress) {
            ConnectToAddressView(recentAddresses: computers.recentAddresses) { connect(to: $0) }
        }
        .frame(minWidth: 560, minHeight: 280)
    }

    private var sidebar: some View {
        List(selection: $filter) {
            Label("All Computers", systemImage: "desktopcomputer")
                .tag(ComputerFilter.all)
            Label("Favorites", systemImage: "star")
                .tag(ComputerFilter.favorites)
            Label("Recent", systemImage: "clock")
                .tag(ComputerFilter.recent)
            if showsNearbyComputers {
                Label("Nearby", systemImage: "dot.radiowaves.left.and.right")
                    .tag(ComputerFilter.nearby)
            }
            if !tagTree.isEmpty {
                Section("Tags") {
                    OutlineGroup(tagTree, children: \.children) { node in
                        Label(node.name, systemImage: "tag")
                            .tag(ComputerFilter.tag(node.path))
                    }
                }
            }
        }
        .navigationSplitViewColumnWidth(min: 160, ideal: 180)
    }

    private var tagTree: [TagNode] {
        TagNode.tree(of: computers.computers.flatMap { $0.tags ?? [] })
    }

    private static func contains(_ path: String, in nodes: [TagNode]) -> Bool {
        nodes.contains { $0.path == path || contains(path, in: $0.children ?? []) }
    }

    private var computerList: some View {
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
            if !shownComputers.isEmpty {
                Section("Computers") {
                    ForEach(shownComputers, content: savedRow)
                }
            }
            if !shownNearbyHosts.isEmpty {
                Section("Nearby") {
                    ForEach(shownNearbyHosts, id: \.name, content: nearbyRow)
                }
            }
        }
        .searchable(text: $searchText, placement: .toolbar, prompt: "Search or enter an address")
        .onSubmit(of: .search) {
            if shownComputers.isEmpty, shownNearbyHosts.isEmpty, let address = typedAddress {
                connect(to: address)
            }
        }
        .contextMenu(forSelectionType: ListItem.self) { items in
            let chosen = savedComputers(in: items)
            let hosts = nearbyHosts(in: items)
            if !items.isEmpty {
                Button("Connect") { connect(items) }
                Button("Connect in New Tab") { connect(items, asTabs: true) }
            }
            if !hosts.isEmpty {
                Button("Add to Computers") { hosts.forEach(add) }
            }
            if !chosen.isEmpty {
                let areFavorites = chosen.allSatisfy { $0.isFavorite == true }
                Button(areFavorites ? "Remove from Favorites" : "Add to Favorites") {
                    setFavorite(!areFavorites, for: chosen)
                }
                Button("Edit…") { editedComputer = chosen.first }
                    .disabled(items.count > 1)
                Button("Duplicate") { chosen.forEach(computers.duplicate) }
                Divider()
                Button("Delete", role: .destructive) { chosen.forEach(computers.remove) }
            }
        } primaryAction: { items in
            connect(items)
        }
        .overlay {
            if computers.computers.isEmpty, nearbyOnlyHosts.isEmpty, searchText.isEmpty {
                ContentUnavailableView {
                    Label("No Computers", systemImage: "desktopcomputer")
                } description: {
                    Text("Add a computer by its IP address or host name.")
                } actions: {
                    Button("Add Computer…") { editedComputer = newComputer() }
                    Button("Connect to Address…") { state.isConnectingToAddress = true }
                }
            } else if shownComputers.isEmpty, shownNearbyHosts.isEmpty, typedAddress == nil {
                ContentUnavailableView("No Matching Computers", systemImage: "line.3.horizontal.decrease.circle")
            }
        }
        .toolbar {
            Menu("Sort By", systemImage: "arrow.up.arrow.down") {
                Picker("Sort By", selection: $sort) {
                    ForEach(ComputerSort.allCases, id: \.self) { order in
                        Text(order.title).tag(order)
                    }
                }
                .pickerStyle(.inline)
            }
            Button("Connect to Address", systemImage: "bolt.horizontal") { state.isConnectingToAddress = true }
            Button("Add Computer", systemImage: "plus") { editedComputer = newComputer() }
            Button("Connect", systemImage: "play.fill") {
                connect(selection)
            }
            .disabled(selection.isEmpty)
        }
    }

    private func savedRow(_ computer: Computer) -> some View {
        ComputerRow(name: computer.name, address: HostAddress(host: computer.address, port: computer.port), platform: computer.platform) {
            if let host = nearby.host(matching: computer) {
                Image(systemName: "dot.radiowaves.left.and.right")
                    .foregroundStyle(.green)
                    .help("On the local network at \(host.connectAddress)")
                    .accessibilityLabel("On the local network")
            }
            if let lastConnected = computer.lastConnected {
                Text(lastConnected, format: .relative(presentation: .named))
                    .font(.callout)
                    .foregroundStyle(.secondary)
                    .help("Last connected")
            }
        }
        .tag(ListItem.saved(computer.id))
    }

    private func nearbyRow(_ host: NearbyHostInfo) -> some View {
        let address = HostAddress(host: host.connectAddress, port: host.port)
        return ComputerRow(name: host.name, address: address, platform: host.platform.map(Platform.init)) {
            if host.needsNewerClient {
                Label("Needs a newer DesktopArc", systemImage: "exclamationmark.triangle")
                    .font(.callout)
                    .foregroundStyle(.secondary)
            }
        }
        .tag(ListItem.nearby(host.name))
    }

    private var shownComputers: [Computer] {
        let filter = filter ?? .all
        let filtered = computers.computers.filter { computer in
            filter.includes(computer, nearby: nearby)
                && (searchText.isEmpty || computer.name.localizedStandardContains(searchText)
                    || computer.address.localizedStandardContains(searchText))
        }
        return sort.sorted(filtered)
    }

    /// Nearby hosts that match no saved computer, which shows them itself.
    private var nearbyOnlyHosts: [NearbyHostInfo] {
        let savedIDs = Set(computers.computers.compactMap(\.hostID))
        return nearby.hosts.filter { host in host.id.map { !savedIDs.contains($0) } ?? true }
    }

    private var shownNearbyHosts: [NearbyHostInfo] {
        guard (filter ?? .all).includesUnsavedHosts else { return [] }
        guard !searchText.isEmpty else { return nearbyOnlyHosts }
        return nearbyOnlyHosts.filter { host in
            host.name.localizedStandardContains(searchText) || host.addresses.contains { $0.localizedStandardContains(searchText) }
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

    /// The saved computers among the items, in list order.
    private func savedComputers(in items: Set<ListItem>) -> [Computer] {
        computers.computers.filter { items.contains(.saved($0.id)) }
    }

    /// The nearby hosts among the items, in list order.
    private func nearbyHosts(in items: Set<ListItem>) -> [NearbyHostInfo] {
        nearby.hosts.filter { items.contains(.nearby($0.name)) }
    }

    private func newComputer() -> Computer {
        Computer(name: "", address: "", port: HostAddress.defaultPort)
    }

    /// Opens a session for each item, in its own window or as tabs of the
    /// session window that was key last.
    private func connect(_ items: Set<ListItem>, asTabs: Bool = false) {
        let sessions = savedComputers(in: items).map { ($0, true) }
            + nearbyHosts(in: items).map { ($0.computer(saving: false), false) }
        for (computer, isSaved) in sessions {
            if asTabs {
                windows.connectInNewTab(to: computer, isSaved: isSaved)
            } else {
                windows.connect(to: computer, isSaved: isSaved)
            }
        }
    }

    private func add(_ host: NearbyHostInfo) {
        computers.save(host.computer(saving: true))
    }

    private func setFavorite(_ isFavorite: Bool, for chosen: [Computer]) {
        for var computer in chosen {
            computer.isFavorite = isFavorite
            computers.save(computer)
        }
    }

    private func connect(to address: HostAddress) {
        windows.connect(to: address)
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
    @State private var stream: StreamSettings
    @State private var clipboard: ClipboardSettings
    @State private var sound: SoundSettings
    /// Tags separated by commas, as the user types them.
    @State private var tagsText: String
    /// The mapping in the editor sheet, a new one without an existing mapping.
    @State private var editedMapping: EditedMapping?
    @Environment(\.dismiss) private var dismiss

    init(computer: Computer, onSave: @escaping (Computer) -> Void) {
        _computer = State(initialValue: computer)
        _keyboard = State(initialValue: computer.keyboard ?? KeyboardSettings())
        _stream = State(initialValue: computer.stream ?? StreamSettings())
        _clipboard = State(initialValue: computer.clipboard ?? ClipboardSettings())
        _sound = State(initialValue: computer.sound ?? SoundSettings())
        _tagsText = State(initialValue: (computer.tags ?? []).joined(separator: ", "))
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
                Toggle("Favorite", isOn: isFavorite)
                TextField("Tags", text: $tagsText, prompt: Text("Home, Work/Servers"))
                Section("Video") {
                    StreamSettingsPickers(settings: $stream, screenRate: NSScreen.main?.maximumFramesPerSecond ?? 60)
                }
                Section("Clipboard") {
                    ClipboardSettingsPickers(settings: $clipboard)
                }
                Section("Sound") {
                    SoundSettingsPickers(settings: $sound)
                }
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
                Section("Mouse") {
                    ForEach(ClickModifier.allCases, id: \.self) { modifier in
                        Picker("\(modifier.title)-click", selection: clickButton(for: modifier)) {
                            Text("Click with \(modifier.title)").tag(UInt16?.none)
                            Text("Right click").tag(UInt16?.some(2))
                            Text("Middle click").tag(UInt16?.some(3))
                        }
                    }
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

    private var isFavorite: Binding<Bool> {
        Binding(
            get: { computer.isFavorite == true },
            set: { computer.isFavorite = $0 }
        )
    }

    /// The button a click with the modifier sends, nil for a click with the modifier held.
    private func clickButton(for modifier: ClickModifier) -> Binding<UInt16?> {
        Binding(
            get: { keyboard.clickMappings?.first { $0.modifier == modifier }?.button },
            set: { button in
                var mappings = keyboard.clickMappings ?? []
                mappings.removeAll { $0.modifier == modifier }
                if let button {
                    mappings.append(ClickMapping(modifier: modifier, button: button))
                }
                keyboard.clickMappings = mappings
            }
        )
    }

    private func save() {
        var saved = computer
        saved.address = address
        saved.keyboard = keyboard
        saved.stream = stream
        saved.clipboard = clipboard
        saved.sound = sound
        let tags = TagNode.tags(parsing: tagsText)
        saved.tags = tags.isEmpty ? nil : tags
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

/// A computer with an icon for its platform, its name and address, and an accessory at the end.
private struct ComputerRow<Accessory: View>: View {
    let name: String
    let address: HostAddress
    let platform: Platform?
    @ViewBuilder let accessory: Accessory

    var body: some View {
        HStack {
            Image(systemName: iconName)
                .font(.title2)
                .foregroundStyle(.secondary)
                .frame(width: 28)
                .accessibilityHidden(true)
            VStack(alignment: .leading, spacing: 2) {
                Text(name)
                    .font(.headline)
                Text(verbatim: address.text)
                    .foregroundStyle(.secondary)
            }
            Spacer()
            accessory
        }
        .padding(.vertical, 4)
    }

    private var iconName: String {
        switch platform {
        case .mac: "desktopcomputer"
        case .windows: "pc"
        case nil: "display"
        }
    }
}
