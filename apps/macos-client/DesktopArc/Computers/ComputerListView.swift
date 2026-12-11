// SPDX-License-Identifier: MPL-2.0

import SwiftUI

/// State of the computer list that menu commands change.
@MainActor
@Observable
final class ComputerListState {
    var isConnectingToAddress = false
    var isImportingFromURL = false
}

/// A row of the computer list. Nearby hosts go by their names, which are
/// unique on the local network, and hosts of the account by their device IDs.
private enum ListItem: Hashable {
    case saved(Computer.ID)
    case nearby(String)
    case account(String)
}

/// How the computer list shows its computers.
enum ComputerListStyle: String {
    case list
    case icons
}

/// The computers in the editor sheet. With several, the editor changes
/// only their settings.
private struct EditedComputers: Identifiable {
    let id = UUID()
    let computers: [Computer]
}

struct ComputerListView: View {
    let computers: ComputerStore
    let nearby: NearbyComputers
    let account: AccountModel
    let windows: SessionWindows
    @Bindable var state: ComputerListState

    @State private var selection: Set<ListItem> = []
    /// The item a Shift-click in the icon view selects from.
    @State private var selectionAnchor: ListItem?
    @State private var filter: ComputerFilter? = .all
    @State private var edited: EditedComputers?
    @State private var searchText = ""
    @AppStorage(AppSettings.showsNearbyComputers) private var showsNearbyComputers = true
    @AppStorage("computerSort") private var sort = ComputerSort.name
    @AppStorage("computerListStyle") private var style = ComputerListStyle.list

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
                if filter?.needsNearbyComputers == true {
                    filter = .all
                }
            }
        }
        .onChange(of: nearby.hosts) { previous, current in
            markSeen(previous + current)
        }
        .onChange(of: account.hosts.isEmpty) { _, isEmpty in
            // The Account filter leaves the sidebar with the account's last host.
            if isEmpty, filter == .account {
                filter = .all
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
        .sheet(item: $edited) { edited in
            ComputerEditor(
                computers: edited.computers,
                templates: computers.computers,
                keyboardProfiles: computers.keyboardProfiles,
                onSaveProfile: computers.saveKeyboardProfile
            ) { $0.forEach(computers.save) }
        }
        .sheet(isPresented: $state.isConnectingToAddress) {
            ConnectToAddressView(recentAddresses: computers.recentAddresses) { connect(to: $0) }
        }
        .sheet(isPresented: $state.isImportingFromURL) {
            ImportFromURLView(computers: computers)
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
            Label("Connected", systemImage: "play.display")
                .tag(ComputerFilter.connected)
            if showsNearbyComputers {
                Label("Nearby", systemImage: "dot.radiowaves.left.and.right")
                    .tag(ComputerFilter.nearby)
                Label("Offline", systemImage: "moon.zzz")
                    .tag(ComputerFilter.offline)
                    .help("Computers that do not answer on the local network")
            }
            if !account.hosts.isEmpty {
                Label("Account", systemImage: "person.crop.circle")
                    .tag(ComputerFilter.account)
                    .help("Computers of your account")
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
        Group {
            switch style {
            case .list: rows
            case .icons: icons
            }
        }
        .searchable(text: $searchText, placement: .toolbar, prompt: "Search or enter an address")
        .onSubmit(of: .search) {
            if shownItems.isEmpty, let address = typedAddress {
                connect(to: address)
            }
        }
        .overlay {
            if computers.computers.isEmpty, nearbyOnlyHosts.isEmpty, accountOnlyHosts.isEmpty, searchText.isEmpty {
                ContentUnavailableView {
                    Label("No Computers", systemImage: "desktopcomputer")
                } description: {
                    Text("Add a computer by its IP address or host name.")
                } actions: {
                    Button("Add Computer…") { edited = EditedComputers(computers: [newComputer()]) }
                    Button("Connect to Address…") { state.isConnectingToAddress = true }
                }
            } else if shownItems.isEmpty, typedAddress == nil {
                ContentUnavailableView("No Matching Computers", systemImage: "line.3.horizontal.decrease.circle")
            }
        }
        .toolbar {
            Picker("View", selection: $style) {
                Label("List", systemImage: "list.bullet").tag(ComputerListStyle.list)
                Label("Icons", systemImage: "square.grid.2x2").tag(ComputerListStyle.icons)
            }
            .pickerStyle(.segmented)
            .help("Show the computers as a list or as icons")
            Menu("Sort By", systemImage: "arrow.up.arrow.down") {
                Picker("Sort By", selection: $sort) {
                    ForEach(ComputerSort.allCases, id: \.self) { order in
                        Text(order.title).tag(order)
                    }
                }
                .pickerStyle(.inline)
            }
            Button("Connect to Address", systemImage: "bolt.horizontal") { state.isConnectingToAddress = true }
            Button("Add Computer", systemImage: "plus") { edited = EditedComputers(computers: [newComputer()]) }
            Button("Connect", systemImage: "play.fill") {
                connect(selection)
            }
            .disabled(selection.isEmpty)
        }
    }

    @ViewBuilder
    private var connectToTypedAddress: some View {
        if let address = typedAddress {
            Button {
                connect(to: address)
            } label: {
                Label("Connect to \(address.text)", systemImage: "arrow.right.circle")
            }
            .buttonStyle(.plain)
        }
    }

    private var rows: some View {
        List(selection: $selection) {
            connectToTypedAddress
                .selectionDisabled()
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
            if !shownAccountHosts.isEmpty {
                Section("Account") {
                    ForEach(shownAccountHosts, id: \.deviceId, content: accountRow)
                }
            }
        }
        .contextMenu(forSelectionType: ListItem.self) { items in
            menu(for: items)
        } primaryAction: { items in
            connect(items)
        }
    }

    /// The computers as icons in a grid. A click selects, Command-click and
    /// Shift-click extend the selection as in the Finder, and a double click connects.
    private var icons: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 12) {
                connectToTypedAddress
                if !shownComputers.isEmpty {
                    iconSection("Computers") {
                        ForEach(shownComputers) { computer in
                            tile(.saved(computer.id), name: computer.name, iconName: computer.iconName) {
                                presenceMarker(for: computer)
                            }
                        }
                    }
                }
                if !shownNearbyHosts.isEmpty {
                    iconSection("Nearby") {
                        ForEach(shownNearbyHosts, id: \.name) { host in
                            tile(.nearby(host.name), name: host.name, iconName: platformIconName(host.platform.map(Platform.init))) {
                                newerClientMarker(for: host)
                            }
                        }
                    }
                }
                if !shownAccountHosts.isEmpty {
                    iconSection("Account") {
                        ForEach(shownAccountHosts, id: \.deviceId) { host in
                            tile(.account(host.deviceId), name: host.name, iconName: platformIconName(host.platform.map(Platform.init))) {
                                accountMarker(for: host)
                            }
                        }
                    }
                }
            }
            .padding()
            .frame(maxWidth: .infinity, alignment: .leading)
        }
        .contentShape(Rectangle())
        .onTapGesture {
            selection = []
        }
    }

    private func iconSection(_ title: String, @ViewBuilder tiles: () -> some View) -> some View {
        VStack(alignment: .leading, spacing: 8) {
            Text(title)
                .font(.headline)
                .foregroundStyle(.secondary)
            LazyVGrid(columns: [GridItem(.adaptive(minimum: 120, maximum: 160), alignment: .top)], alignment: .leading, spacing: 12) {
                tiles()
            }
        }
    }

    private func tile(_ item: ListItem, name: String, iconName: String, @ViewBuilder marker: () -> some View) -> some View {
        ComputerTile(name: name, iconName: iconName, isSelected: selection.contains(item), marker: marker)
            .onTapGesture(count: 2) {
                connect([item])
            }
            .simultaneousGesture(TapGesture().onEnded { select(item) })
            .contextMenu {
                menu(for: selection.contains(item) ? selection : [item])
            }
    }

    /// Selects an item of the icon view for a click with the modifiers the user holds.
    private func select(_ item: ListItem) {
        let modifiers = NSEvent.modifierFlags
        if modifiers.contains(.command) {
            if selection.remove(item) == nil {
                selection.insert(item)
            }
        } else if modifiers.contains(.shift), let anchor = selectionAnchor,
                  let start = shownItems.firstIndex(of: anchor), let end = shownItems.firstIndex(of: item) {
            selection.formUnion(shownItems[min(start, end)...max(start, end)])
            return
        } else {
            selection = [item]
        }
        selectionAnchor = item
    }

    /// The items in the order the list shows them.
    private var shownItems: [ListItem] {
        shownComputers.map { ListItem.saved($0.id) } + shownNearbyHosts.map { ListItem.nearby($0.name) }
            + shownAccountHosts.map { ListItem.account($0.deviceId) }
    }

    @ViewBuilder
    private func menu(for items: Set<ListItem>) -> some View {
        let chosen = savedComputers(in: items)
        let hosts = nearbyHosts(in: items)
        let accountHosts = accountHosts(in: items)
        let connected = chosen.filter { windows.sessionComputerIDs.contains($0.id) }
        if !items.isEmpty {
            Button("Connect") { connect(items) }
            Button("Connect in New Tab") { connect(items, asTabs: true) }
        }
        if !connected.isEmpty {
            Button("Disconnect") { connected.forEach { windows.disconnect($0.id) } }
        }
        let wakeable = chosen.filter(\.canWake)
        if !wakeable.isEmpty {
            Button("Wake") {
                for computer in wakeable {
                    guard computer.wake() else { return }
                }
            }
        }
        if !hosts.isEmpty || !accountHosts.isEmpty {
            Button("Add to Computers") {
                hosts.forEach(add)
                accountHosts.forEach(add)
            }
        }
        if !chosen.isEmpty {
            let areFavorites = chosen.allSatisfy { $0.isFavorite == true }
            Button(areFavorites ? "Remove from Favorites" : "Add to Favorites") {
                setFavorite(!areFavorites, for: chosen)
            }
            Button(chosen.count > 1 ? "Edit \(chosen.count) Computers…" : "Edit…") {
                edited = EditedComputers(computers: chosen)
            }
            Button("Duplicate") { chosen.forEach(computers.duplicate) }
            Divider()
            Button("Delete", role: .destructive) { chosen.forEach(computers.remove) }
        }
    }

    private func savedRow(_ computer: Computer) -> some View {
        let detail = computer.address.isEmpty
            ? "Through your account"
            : HostAddress(host: computer.address, port: computer.port).text
        return ComputerRow(name: computer.name, detail: detail, iconName: computer.iconName) {
            presenceMarker(for: computer)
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
        return ComputerRow(name: host.name, detail: address.text, iconName: platformIconName(host.platform.map(Platform.init))) {
            newerClientMarker(for: host)
        }
        .tag(ListItem.nearby(host.name))
    }

    private func accountRow(_ host: AccountHost) -> some View {
        ComputerRow(name: host.name, detail: "Through your account", iconName: platformIconName(host.platform.map(Platform.init))) {
            accountMarker(for: host)
        }
        .tag(ListItem.account(host.deviceId))
    }

    /// Whether the computer answers on the local network, or when it last
    /// did, and whether it is online in the account.
    @ViewBuilder
    private func presenceMarker(for computer: Computer) -> some View {
        if let host = nearby.host(matching: computer) {
            Image(systemName: "dot.radiowaves.left.and.right")
                .foregroundStyle(.green)
                .help("On the local network at \(host.connectAddress)")
                .accessibilityLabel("On the local network")
        } else if showsNearbyComputers, let lastSeen = computer.lastSeen {
            Image(systemName: "dot.radiowaves.left.and.right")
                .foregroundStyle(.tertiary)
                .help("Last seen on the local network \(lastSeen.formatted(.relative(presentation: .named)))")
                .accessibilityLabel("Not on the local network")
        }
        if let host = account.host(matching: computer) {
            accountMarker(for: host)
        }
    }

    /// Whether the host is online in the account, who is in its session,
    /// or when it was last online.
    @ViewBuilder
    private func accountMarker(for host: AccountHost) -> some View {
        if host.online {
            if host.userCount > 0 {
                Label("\(host.userCount)", systemImage: "person.2")
                    .font(.callout)
                    .foregroundStyle(.secondary)
                    .help(host.users.isEmpty
                        ? "\(host.userCount) in a session"
                        : "In a session: \(host.users.formatted(.list(type: .and)))")
            }
            Image(systemName: "person.crop.circle.badge.checkmark")
                .foregroundStyle(.green)
                .help("Online in your account")
                .accessibilityLabel("Online in your account")
        } else {
            Image(systemName: "person.crop.circle")
                .foregroundStyle(.tertiary)
                .help(host.lastSeen.map {
                    "Last online in your account \(Date(timeIntervalSince1970: TimeInterval($0)).formatted(.relative(presentation: .named)))"
                } ?? "Offline in your account")
                .accessibilityLabel("Offline in your account")
        }
    }

    @ViewBuilder
    private func newerClientMarker(for host: NearbyHostInfo) -> some View {
        if host.needsNewerClient {
            Label("Needs a newer DesktopArc", systemImage: "exclamationmark.triangle")
                .font(.callout)
                .foregroundStyle(.secondary)
        }
    }

    /// Notes the time and the adapter addresses for saved computers whose
    /// hosts appeared on or left the local network.
    private func markSeen(_ hosts: [NearbyHostInfo]) {
        for host in hosts {
            guard let hostID = host.id else { continue }
            for computer in computers.computers where computer.hostID == hostID {
                computers.update(computer.id) { saved in
                    saved.lastSeen = .now
                    saved.addMACAddresses(host.macAddresses)
                }
            }
        }
    }

    private var shownComputers: [Computer] {
        let filter = filter ?? .all
        let filtered = computers.computers.filter { computer in
            filter.includes(computer, nearby: nearby, account: account, sessions: windows)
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

    /// Hosts of the account that match no saved computer and no nearby
    /// host, which show them themselves.
    private var accountOnlyHosts: [AccountHost] {
        let savedFingerprints = Set(computers.computers.compactMap(\.pinnedFingerprint))
        let savedIDs = Set(computers.computers.compactMap(\.hostID))
        let nearbyIDs = Set(nearby.hosts.compactMap(\.id))
        return account.hosts.filter { host in
            !savedFingerprints.contains(host.fingerprint) && !savedIDs.contains(host.shortId) && !nearbyIDs.contains(host.shortId)
        }
    }

    private var shownAccountHosts: [AccountHost] {
        guard (filter ?? .all).includesAccountHosts else { return [] }
        guard !searchText.isEmpty else { return accountOnlyHosts }
        return accountOnlyHosts.filter { $0.name.localizedStandardContains(searchText) }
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

    /// The hosts of the account among the items, in list order.
    private func accountHosts(in items: Set<ListItem>) -> [AccountHost] {
        account.hosts.filter { items.contains(.account($0.deviceId)) }
    }

    private func newComputer() -> Computer {
        Computer(name: "", address: "", port: HostAddress.defaultPort)
    }

    /// Opens a session for each item, in its own window or as tabs of the
    /// session window that was key last.
    private func connect(_ items: Set<ListItem>, asTabs: Bool = false) {
        let sessions = savedComputers(in: items).map { ($0, true) }
            + nearbyHosts(in: items).map { ($0.computer(saving: false), false) }
            + accountHosts(in: items).map { ($0.computer, false) }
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

    private func add(_ host: AccountHost) {
        computers.save(host.computer)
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
    /// With several computers, the editor changes their settings and adds
    /// tags, and leaves their names and addresses alone.
    let edited: [Computer]
    /// Saved computers whose settings a new computer can start from.
    let templates: [Computer]
    let keyboardProfiles: [SharedKeyboardProfile]
    let onSaveProfile: (SharedKeyboardProfile) -> Void
    let onSave: ([Computer]) -> Void

    @State private var computer: Computer
    /// The keyboard and mouse settings in the editor, of the chosen shared
    /// profile or of the computers themselves.
    @State private var keyboard: KeyboardSettings
    @State private var keyboardProfileID: SharedKeyboardProfile.ID?
    /// Profiles shared in this editor, saved with the computer.
    @State private var newProfiles: [SharedKeyboardProfile] = []
    @State private var isNamingProfile = false
    @State private var profileName = ""
    @State private var stream: StreamSettings
    @State private var clipboard: ClipboardSettings
    @State private var fileTransfer: FileTransferSettings
    @State private var sound: SoundSettings
    @State private var display: DisplaySettings
    @State private var startsObserving: Bool
    /// Tags separated by commas, as the user types them. With several
    /// computers, the tags that saving adds to each.
    @State private var tagsText: String
    /// The saved computer whose settings a new computer copies.
    @State private var templateID: Computer.ID?
    /// The mapping in the editor sheet, a new one without an existing mapping.
    @State private var editedMapping: EditedMapping?
    /// The Send Keys entry in the editor sheet, a new one without an existing entry.
    @State private var editedSendKeys: EditedSendKeys?
    @Environment(\.dismiss) private var dismiss

    init(
        computers edited: [Computer],
        templates: [Computer],
        keyboardProfiles: [SharedKeyboardProfile],
        onSaveProfile: @escaping (SharedKeyboardProfile) -> Void,
        onSave: @escaping ([Computer]) -> Void
    ) {
        let computer = edited[0]
        self.edited = edited
        self.templates = templates
        self.keyboardProfiles = keyboardProfiles
        self.onSaveProfile = onSaveProfile
        self.onSave = onSave
        let profile = keyboardProfiles.first { $0.id == computer.keyboardProfileID }
        _computer = State(initialValue: computer)
        _keyboard = State(initialValue: profile?.settings ?? computer.keyboard ?? KeyboardSettings())
        _keyboardProfileID = State(initialValue: profile?.id)
        _stream = State(initialValue: computer.stream ?? StreamSettings())
        _clipboard = State(initialValue: computer.clipboard ?? ClipboardSettings())
        _fileTransfer = State(initialValue: computer.fileTransfer ?? FileTransferSettings())
        _sound = State(initialValue: computer.sound ?? SoundSettings())
        _display = State(initialValue: computer.display ?? DisplaySettings())
        _startsObserving = State(initialValue: computer.startsObserving ?? false)
        _tagsText = State(initialValue: edited.count > 1 ? "" : (computer.tags ?? []).joined(separator: ", "))
    }

    private var editsSeveral: Bool {
        edited.count > 1
    }

    /// A computer that is not in the computer list yet.
    private var isNew: Bool {
        !templates.contains { $0.id == computer.id }
    }

    /// Names target keys for the host's platform, or for Windows before the first sign-in.
    private var host: Platform {
        computer.platform ?? .windows
    }

    var body: some View {
        VStack(spacing: 0) {
            Form {
                if editsSeveral {
                    Section {
                        TextField("Add tags", text: $tagsText, prompt: Text("Home, Work/Servers"))
                    } header: {
                        Text("\(edited.count) Computers")
                    } footer: {
                        Text("The settings below start from \(computer.name). Saving gives all \(edited.count) computers these settings.")
                    }
                } else {
                    TextField("Address", text: $computer.address, prompt: Text("IP address or host name"))
                    TextField("Port", value: $computer.port, format: .number.grouping(.never))
                    TextField("Name", text: $computer.name, prompt: Text("Same as the address"))
                    Toggle("Favorite", isOn: isFavorite)
                    TextField("Tags", text: $tagsText, prompt: Text("Home, Work/Servers"))
                    Picker("Icon", selection: $computer.icon) {
                        Label("Automatic", systemImage: platformIconName(computer.platform)).tag(String?.none)
                        ForEach(computerIcons, id: \.symbol) { icon in
                            Label(icon.title, systemImage: icon.symbol).tag(String?.some(icon.symbol))
                        }
                    }
                    if isNew, !templates.isEmpty {
                        Picker("Copy settings from", selection: $templateID) {
                            Text("None").tag(Computer.ID?.none)
                            ForEach(templates) { template in
                                Text(template.name).tag(Computer.ID?.some(template.id))
                            }
                        }
                        .onChange(of: templateID) { _, id in
                            copySettings(from: templates.first { $0.id == id })
                        }
                    }
                }
                Section("Connection") {
                    Toggle("Start sessions in observe mode", isOn: $startsObserving)
                    Text("In observe mode a session shows the remote computer without sending keys, clicks, or the clipboard. Session > Observe Only switches it during a session, also with Control-Option-Command-O.")
                        .font(.callout)
                        .foregroundStyle(.secondary)
                }
                Section("Video") {
                    StreamSettingsPickers(settings: $stream, screenRate: NSScreen.main?.maximumFramesPerSecond ?? 60)
                    Picker("Codec", selection: codec) {
                        ForEach(CodecSetting.allCases, id: \.self) { codec in
                            Text(codec.title).tag(codec)
                                .disabled(!codec.isAvailable)
                        }
                    }
                    .help("Applies when a session connects. Hosts that cannot encode the codec, or that pick codecs themselves, stream another one. AV1 needs a Mac that decodes it in hardware, from the M3 on.")
                    Picker("Color", selection: colorFormat) {
                        ForEach(ColorFormatSetting.allCases, id: \.self) { format in
                            Text(format.title).tag(format)
                                .disabled(!format.isAvailable)
                        }
                    }
                    .help("Applies when a session connects. 4:4:4 keeps colored text sharp and 10-bit removes banding, at a higher bitrate. Hosts that cannot encode the format stream 4:2:0 8-bit.")
                }
                Section("Display") {
                    DisplaySettingsPickers(settings: $display, hostKeepsDisplays: true)
                    CustomVirtualSizeFields(settings: $display)
                    DisplayPresetList(settings: $display)
                    Text("A virtual display needs a host that offers one. Sessions with other hosts show the host's monitors. Save presets with Session > Save Current Display Layout as Preset….")
                        .font(.callout)
                        .foregroundStyle(.secondary)
                }
                Section("Clipboard") {
                    ClipboardSettingsPickers(settings: $clipboard)
                }
                Section("File Transfer") {
                    FileTransferSettingsPickers(settings: $fileTransfer)
                    Text("Files cross while this Mac controls the remote computer. Send them with Session > Send Files… or by dropping them on the session window.")
                        .font(.callout)
                        .foregroundStyle(.secondary)
                }
                Section("Sound") {
                    SoundSettingsPickers(settings: $sound)
                    TextField("Custom sound delay in ms", value: soundDelay, format: .number)
                        .help("From 0 to 500 ms, for a picture that trails the sound")
                        .disabled(!sound.playsOnMac)
                }
                Section("Microphone") {
                    MicrophoneSettingsPickers(settings: $sound)
                    Text("The microphone goes to the remote computer while this Mac controls it. Windows computers need a virtual audio cable for it.")
                        .font(.callout)
                        .foregroundStyle(.secondary)
                }
                Section("Keyboard") {
                    Picker("Settings", selection: profileSelection) {
                        Text("For this computer").tag(SharedKeyboardProfile.ID?.none)
                        ForEach(allProfiles) { profile in
                            Text(profile.name).tag(SharedKeyboardProfile.ID?.some(profile.id))
                        }
                    }
                    if let profile = allProfiles.first(where: { $0.id == keyboardProfileID }) {
                        Text("Changes to the keyboard and mouse settings apply to every computer that uses \(profile.name).")
                            .font(.callout)
                            .foregroundStyle(.secondary)
                    } else {
                        Button("Share as Profile…") {
                            profileName = ""
                            isNamingProfile = true
                        }
                    }
                    Picker("Key layout", selection: $keyboard.layout) {
                        Text("Automatic").tag(Platform?.none)
                        Text("Mac (Control, Option, Command)").tag(Platform?.some(.mac))
                        Text("Windows (Ctrl, Win, Alt)").tag(Platform?.some(.windows))
                    }
                    Toggle("Convert Mac shortcuts such as Command+C on Windows hosts", isOn: $keyboard.convertsShortcuts)
                        .disabled(keyboard.layout == .windows)
                    Toggle("Send Option and Command only with the next key or when released", isOn: delaysModifiers)
                        .help("Shortcuts that macOS handles itself, such as Command-Tab, then leave no key down on the remote computer")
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
                Section("Send Keys Menu") {
                    ForEach(keyboard.customSendKeys ?? []) { entry in
                        HStack {
                            Text(entry.title)
                            Spacer()
                            if let shortcut = entry.shortcut {
                                Text("⌃⌥⌘\(shortcut)")
                                    .foregroundStyle(.secondary)
                            }
                            Button("Edit…") { editedSendKeys = EditedSendKeys(entry: entry) }
                            Button("Remove", systemImage: "minus.circle") {
                                keyboard.customSendKeys?.removeAll { $0.id == entry.id }
                            }
                            .labelStyle(.iconOnly)
                            .buttonStyle(.borderless)
                        }
                    }
                    Button("Add Send Keys Entry…") { editedSendKeys = EditedSendKeys(entry: nil) }
                }
                Section("Mouse") {
                    ForEach(ClickModifier.allCases, id: \.self) { modifier in
                        Picker("\(modifier.title)-click", selection: clickButton(for: modifier)) {
                            Text("Click with \(modifier.title)").tag(UInt16?.none)
                            Text("Right click").tag(UInt16?.some(2))
                            Text("Middle click").tag(UInt16?.some(3))
                        }
                    }
                    Toggle("Capture the mouse when a game asks for it", isOn: capturesMouseAutomatically)
                        .help("Games that turn the view with the mouse then get its motion. Control-Option-Command-G releases the mouse.")
                    Toggle("Send pens and tablets as a mouse", isOn: sendsPenAsMouse)
                        .help("Remote computers that take pen input otherwise receive the pressure, tilt, and eraser of the pen.")
                    Toggle("Send game controllers", isOn: sendsGameControllers)
                        .help("Remote computers that create game controllers receive the controllers connected to this Mac while the session window is in front.")
                    Button("Restore Keyboard and Mouse Defaults") { keyboard = KeyboardSettings() }
                        .disabled(keyboard == KeyboardSettings())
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
        .alert("Share as Profile", isPresented: $isNamingProfile) {
            TextField("Name", text: $profileName)
            Button("Share") {
                let profile = SharedKeyboardProfile(name: profileName.trimmingCharacters(in: .whitespaces), settings: keyboard)
                newProfiles.append(profile)
                keyboardProfileID = profile.id
            }
            .disabled(profileName.trimmingCharacters(in: .whitespaces).isEmpty)
            Button("Cancel", role: .cancel) {}
        } message: {
            Text("Other computers can then use these keyboard and mouse settings, and a change applies to all of them.")
        }
        .sheet(item: $editedMapping) { edited in
            KeyMappingEditor(mapping: edited.mapping, host: host) { mapping in
                if let index = keyboard.mappings.firstIndex(where: { $0.id == mapping.id }) {
                    keyboard.mappings[index] = mapping
                } else {
                    keyboard.mappings.append(mapping)
                }
            }
        }
        .sheet(item: $editedSendKeys) { edited in
            let otherEntries = (keyboard.customSendKeys ?? []).filter { $0.id != edited.entry?.id }
            CustomSendKeysEditor(entry: edited.entry, host: host, takenShortcuts: Set(otherEntries.compactMap(\.shortcut))) { entry in
                var entries = keyboard.customSendKeys ?? []
                if let index = entries.firstIndex(where: { $0.id == entry.id }) {
                    entries[index] = entry
                } else {
                    entries.append(entry)
                }
                keyboard.customSendKeys = entries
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

    private var delaysModifiers: Binding<Bool> {
        Binding(
            get: { keyboard.delaysModifiers ?? true },
            set: { keyboard.delaysModifiers = $0 }
        )
    }

    private var capturesMouseAutomatically: Binding<Bool> {
        Binding(
            get: { keyboard.capturesMouseAutomatically ?? false },
            set: { keyboard.capturesMouseAutomatically = $0 }
        )
    }

    private var sendsPenAsMouse: Binding<Bool> {
        Binding(
            get: { keyboard.sendsPenAsMouse ?? false },
            set: { keyboard.sendsPenAsMouse = $0 }
        )
    }

    private var sendsGameControllers: Binding<Bool> {
        Binding(
            get: { keyboard.sendsGameControllers ?? true },
            set: { keyboard.sendsGameControllers = $0 }
        )
    }

    private var soundDelay: Binding<Int> {
        Binding(
            get: { sound.syncDelayMs ?? 0 },
            set: { sound.syncDelayMs = min(max($0, 0), 500) }
        )
    }

    private var codec: Binding<CodecSetting> {
        Binding(
            get: { stream.codec ?? .automatic },
            set: { stream.codec = $0 }
        )
    }

    private var colorFormat: Binding<ColorFormatSetting> {
        Binding(
            get: { stream.colorFormat ?? .yuv420 },
            set: { stream.colorFormat = $0 }
        )
    }

    private var allProfiles: [SharedKeyboardProfile] {
        keyboardProfiles + newProfiles
    }

    /// Choosing a profile shows its settings, and choosing none shows the computer's own.
    private var profileSelection: Binding<SharedKeyboardProfile.ID?> {
        Binding(
            get: { keyboardProfileID },
            set: { id in
                keyboardProfileID = id
                keyboard = allProfiles.first { $0.id == id }?.settings ?? computer.keyboard ?? KeyboardSettings()
            }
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

    /// Takes the settings and tags of a template, or the defaults without one.
    private func copySettings(from template: Computer?) {
        keyboardProfileID = keyboardProfiles.first { $0.id == template?.keyboardProfileID }?.id
        keyboard = keyboardProfiles.first { $0.id == keyboardProfileID }?.settings ?? template?.keyboard ?? KeyboardSettings()
        stream = template?.stream ?? StreamSettings()
        clipboard = template?.clipboard ?? ClipboardSettings()
        fileTransfer = template?.fileTransfer ?? FileTransferSettings()
        sound = template?.sound ?? SoundSettings()
        display = template?.display ?? DisplaySettings()
        startsObserving = template?.startsObserving ?? false
        tagsText = (template?.tags ?? []).joined(separator: ", ")
    }

    private func applySettings(to computer: inout Computer) {
        computer.keyboardProfileID = keyboardProfileID
        // A computer on a shared profile keeps its own settings for when it leaves the profile.
        if keyboardProfileID == nil {
            computer.keyboard = keyboard
        }
        computer.stream = stream
        computer.clipboard = clipboard
        computer.fileTransfer = fileTransfer
        computer.sound = sound
        computer.display = display
        computer.startsObserving = startsObserving
    }

    private func save() {
        if var profile = allProfiles.first(where: { $0.id == keyboardProfileID }) {
            profile.settings = keyboard
            onSaveProfile(profile)
        }
        let tags = TagNode.tags(parsing: tagsText)
        if editsSeveral {
            onSave(edited.map { original in
                var saved = original
                applySettings(to: &saved)
                let existingTags = original.tags ?? []
                let allTags = existingTags + tags.filter { !existingTags.contains($0) }
                saved.tags = allTags.isEmpty ? nil : allTags
                return saved
            })
            return
        }
        var saved = computer
        saved.address = address
        applySettings(to: &saved)
        saved.tags = tags.isEmpty ? nil : tags
        saved.name = computer.name.trimmingCharacters(in: .whitespacesAndNewlines)
        if saved.name.isEmpty {
            saved.name = address
        }
        onSave([saved])
    }
}

/// The mapping in the key mapping sheet, nil for a new one.
private struct EditedMapping: Identifiable {
    let id = UUID()
    let mapping: KeyMapping?
}

private struct EditedSendKeys: Identifiable {
    let id = UUID()
    let entry: CustomSendKeys?
}

/// The symbol of a host's platform.
private func platformIconName(_ platform: Platform?) -> String {
    switch platform {
    case .mac: "desktopcomputer"
    case .windows: "pc"
    case nil: "display"
    }
}

/// Symbols the user can choose for a computer.
private let computerIcons: [(title: String, symbol: String)] = [
    ("Desktop", "desktopcomputer"),
    ("PC", "pc"),
    ("Display", "display"),
    ("Laptop", "laptopcomputer"),
    ("Mac mini", "macmini"),
    ("Mac Pro", "macpro.gen3"),
    ("Server", "server.rack"),
    ("TV", "tv"),
    ("Game Console", "gamecontroller"),
    ("Home", "house"),
    ("Office", "building.2"),
    ("Work", "briefcase"),
    ("Studio", "paintpalette"),
    ("Workshop", "hammer"),
]

private extension Computer {
    var iconName: String {
        icon ?? platformIconName(platform)
    }
}

/// A computer in the icon view, with a large icon for its platform, its
/// name, and a marker beside the name.
private struct ComputerTile<Marker: View>: View {
    let name: String
    let iconName: String
    let isSelected: Bool
    @ViewBuilder let marker: Marker

    var body: some View {
        VStack(spacing: 6) {
            Image(systemName: iconName)
                .font(.system(size: 44))
                .foregroundStyle(.secondary)
                .frame(height: 56)
                .accessibilityHidden(true)
            HStack(spacing: 4) {
                Text(name)
                    .lineLimit(2)
                    .multilineTextAlignment(.center)
                marker
                    .labelStyle(.iconOnly)
            }
        }
        .padding(8)
        .frame(maxWidth: .infinity)
        .background(isSelected ? Color.accentColor.opacity(0.25) : .clear, in: RoundedRectangle(cornerRadius: 8))
        .contentShape(RoundedRectangle(cornerRadius: 8))
        .accessibilityElement(children: .combine)
        .accessibilityAddTraits(isSelected ? [.isButton, .isSelected] : .isButton)
    }
}

/// A computer with an icon for its platform, its name and address, and an accessory at the end.
private struct ComputerRow<Accessory: View>: View {
    let name: String
    /// The address, or how the list reaches the computer.
    let detail: String
    let iconName: String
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
                Text(verbatim: detail)
                    .foregroundStyle(.secondary)
            }
            Spacer()
            accessory
        }
        .padding(.vertical, 4)
    }
}
