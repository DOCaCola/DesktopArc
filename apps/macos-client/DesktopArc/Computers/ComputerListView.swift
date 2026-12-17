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
            sidebarItem(.all, systemImage: "desktopcomputer")
            sidebarItem(.favorites, systemImage: "star")
            sidebarItem(.recent, systemImage: "clock")
            sidebarItem(.connected, systemImage: "play.display", badge: windows.liveSessions.count)
            if showsNearbyComputers {
                sidebarItem(.nearby, systemImage: "dot.radiowaves.left.and.right", badge: nearby.hosts.count)
                sidebarItem(.offline, systemImage: "moon.zzz")
                    .help("Computers that do not answer on the local network")
            }
            if !account.hosts.isEmpty {
                sidebarItem(.account, systemImage: "person.crop.circle")
                    .help("Computers of your account")
            }
            if !tagTree.isEmpty {
                Section("Tags") {
                    OutlineGroup(tagTree, children: \.children) { node in
                        sidebarItem(.tag(node.path), systemImage: "tag")
                    }
                }
            }
        }
        .navigationSplitViewColumnWidth(min: 160, ideal: 180)
    }

    /// A row of the sidebar with an optional count, where zero shows none. The
    /// count goes on before the tag, because a modifier after the tag hides it
    /// from the list's selection.
    private func sidebarItem(_ filter: ComputerFilter, systemImage: String, badge: Int = 0) -> some View {
        Label(filter.title, systemImage: systemImage)
            .badge(badge)
            .tag(filter)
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
        .navigationTitle((filter ?? .all).title)
        .navigationSubtitle(shownItems.count == 1 ? "1 computer" : "\(shownItems.count) computers")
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
            .help("Sort the computers")
            Button("Add Computer", systemImage: "plus") { edited = EditedComputers(computers: [newComputer()]) }
                .help("Add a computer")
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
            Section {
                ForEach(shownComputers, content: savedRow)
            } header: {
                sectionTitle("Computers", isShown: !shownComputers.isEmpty)
            }
            Section {
                ForEach(shownNearbyHosts, id: \.name, content: nearbyRow)
            } header: {
                sectionTitle("Nearby", isShown: !shownNearbyHosts.isEmpty)
            }
            Section {
                ForEach(shownAccountHosts, id: \.deviceId, content: accountRow)
            } header: {
                sectionTitle("Account", isShown: !shownAccountHosts.isEmpty)
            }
        }
        .contextMenu(forSelectionType: ListItem.self) { items in
            menu(for: items)
        } primaryAction: { items in
            connect(items)
        }
    }

    /// A section's title, shown while the list has more than one kind of computer.
    @ViewBuilder
    private func sectionTitle(_ title: String, isShown: Bool) -> some View {
        let shownKinds = [shownComputers.isEmpty, shownNearbyHosts.isEmpty, shownAccountHosts.isEmpty].count { !$0 }
        if isShown, shownKinds > 1 {
            Text(title)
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
                            tile(.saved(computer.id), name: computer.name, iconName: computer.iconName, status: status(of: computer)) {
                                EmptyView()
                            }
                        }
                    }
                }
                if !shownNearbyHosts.isEmpty {
                    iconSection("Nearby") {
                        ForEach(shownNearbyHosts, id: \.name) { host in
                            tile(.nearby(host.name), name: host.name, iconName: platformIconName(host.platform.map(Platform.init)), status: status(of: host)) {
                                newerClientMarker(for: host)
                            }
                        }
                    }
                }
                if !shownAccountHosts.isEmpty {
                    iconSection("Account") {
                        ForEach(shownAccountHosts, id: \.deviceId) { host in
                            tile(.account(host.deviceId), name: host.name, iconName: platformIconName(host.platform.map(Platform.init)), status: status(of: host)) {
                                EmptyView()
                            }
                        }
                    }
                }
            }
            .padding()
            .frame(maxWidth: .infinity, alignment: .leading)
        }
        .background(Color(nsColor: .controlBackgroundColor))
        .contentShape(Rectangle())
        .onTapGesture {
            selection = []
        }
    }

    private func iconSection(_ title: String, @ViewBuilder tiles: () -> some View) -> some View {
        VStack(alignment: .leading, spacing: 8) {
            sectionTitle(title, isShown: true)
                .font(.headline)
                .foregroundStyle(.secondary)
            LazyVGrid(columns: [GridItem(.adaptive(minimum: 110, maximum: 140), alignment: .top)], alignment: .leading, spacing: 16) {
                tiles()
            }
        }
    }

    private func tile(
        _ item: ListItem, name: String, iconName: String, status: ComputerStatus?, @ViewBuilder marker: () -> some View
    ) -> some View {
        ComputerTile(name: name, iconName: iconName, status: status, isSelected: selection.contains(item), marker: marker)
            .onTapGesture(count: 2) {
                connect([item])
            }
            .simultaneousGesture(TapGesture().onEnded { select(item) })
            .accessibilityAction {
                select(item)
            }
            .accessibilityAction(named: "Connect") {
                connect([item])
            }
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
        let connected = chosen.filter { windows.activity(of: $0.id) != nil }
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
        return ComputerRow(name: computer.name, detail: detail, iconName: computer.iconName, status: status(of: computer)) {
            peopleLabel(for: account.host(matching: computer))
            if let activity = windows.activity(of: computer.id) {
                Text(Self.title(of: activity))
                    .font(.callout)
                    .foregroundStyle(.secondary)
            } else if let lastConnected = computer.lastConnected {
                Text(lastConnected, format: .relative(presentation: .named))
                    .font(.callout)
                    .foregroundStyle(.secondary)
                    .help("Last connected")
            }
        }
        .tag(ListItem.saved(computer.id))
    }

    private static func title(of activity: SessionActivity) -> String {
        switch activity {
        case .connecting: "Connecting…"
        case .connected: "Connected"
        case .reconnecting: "Reconnecting…"
        }
    }

    private func nearbyRow(_ host: NearbyHostInfo) -> some View {
        let address = HostAddress(host: host.connectAddress, port: host.port)
        return ComputerRow(
            name: host.name, detail: address.text, iconName: platformIconName(host.platform.map(Platform.init)), status: status(of: host)
        ) {
            newerClientMarker(for: host)
        }
        .tag(ListItem.nearby(host.name))
    }

    private func accountRow(_ host: AccountHost) -> some View {
        ComputerRow(
            name: host.name, detail: "Through your account", iconName: platformIconName(host.platform.map(Platform.init)), status: status(of: host)
        ) {
            peopleLabel(for: host)
        }
        .tag(ListItem.account(host.deviceId))
    }

    /// Whether the computer answers on the local network or is online in the
    /// account, or when it last was.
    private func status(of computer: Computer) -> ComputerStatus? {
        if let host = nearby.host(matching: computer) {
            return status(of: host)
        }
        if let host = account.host(matching: computer) {
            return status(of: host)
        }
        if showsNearbyComputers, let lastSeen = computer.lastSeen {
            return ComputerStatus(
                isOnline: false,
                description: "Last seen on the local network \(lastSeen.formatted(.relative(presentation: .named)))"
            )
        }
        return nil
    }

    private func status(of host: NearbyHostInfo) -> ComputerStatus {
        ComputerStatus(isOnline: true, description: "On the local network at \(host.connectAddress)")
    }

    private func status(of host: AccountHost) -> ComputerStatus {
        guard host.online else {
            return ComputerStatus(
                isOnline: false,
                description: host.lastSeen.map {
                    "Last online in your account \(Date(timeIntervalSince1970: TimeInterval($0)).formatted(.relative(presentation: .named)))"
                } ?? "Offline in your account"
            )
        }
        return ComputerStatus(isOnline: true, description: "Online in your account")
    }

    /// How many people are in a session on the host.
    @ViewBuilder
    private func peopleLabel(for host: AccountHost?) -> some View {
        if let host, host.online, host.userCount > 0 {
            Label("\(host.userCount)", systemImage: "person.2.fill")
                .font(.callout)
                .foregroundStyle(.secondary)
                .help(host.users.isEmpty
                    ? "\(host.userCount) in a session"
                    : "In a session: \(host.users.formatted(.list(type: .and)))")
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
    @State private var selectedRecent: String?
    @Environment(\.dismiss) private var dismiss

    var body: some View {
        VStack(alignment: .leading, spacing: 12) {
            Text("Connect to Address")
                .font(.headline)
            TextField("Address", text: $text, prompt: Text("IP address or host name, with an optional port"))
                .labelsHidden()
                .onSubmit(connect)
            if !recentAddresses.isEmpty {
                Text("Recent Addresses")
                    .font(.subheadline)
                    .foregroundStyle(.secondary)
                List(recentAddresses, id: \.self, selection: $selectedRecent) { address in
                    Label(address, systemImage: "clock")
                }
                .listStyle(.bordered)
                .alternatingRowBackgrounds()
                .frame(height: 120)
                .contextMenu(forSelectionType: String.self) { _ in
                } primaryAction: { _ in
                    connect()
                }
                .onChange(of: selectedRecent) { _, address in
                    if let address {
                        text = address
                    }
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
        .frame(width: 420)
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
    @State private var pane = EditorPane.general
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
            header
            Picker("Settings", selection: $pane) {
                ForEach(EditorPane.allCases, id: \.self) { pane in
                    Text(pane.title).tag(pane)
                }
            }
            .pickerStyle(.segmented)
            .labelsHidden()
            .fixedSize()
            Form {
                switch pane {
                case .general: generalPane
                case .display: displayPane
                case .video: videoPane
                case .sound: soundPane
                case .keyboard: keyboardPane
                case .mouse: mousePane
                case .sharing: sharingPane
                }
            }
            .formStyle(.grouped)
            Divider()
            HStack {
                Spacer()
                Button("Cancel", role: .cancel) { dismiss() }
                    .keyboardShortcut(.cancelAction)
                Button(isNew ? "Add" : "Save") {
                    save()
                    dismiss()
                }
                .keyboardShortcut(.defaultAction)
                .disabled(address.isEmpty)
            }
            .padding()
        }
        .frame(width: 580, height: 560)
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

    /// The computer's icon, name, and address, or the number of computers.
    private var header: some View {
        HStack(spacing: 12) {
            ComputerIcon(symbol: computer.iconName, size: 48, status: nil)
            VStack(alignment: .leading, spacing: 2) {
                Text(headerTitle)
                    .font(.title3)
                    .fontWeight(.semibold)
                    .lineLimit(1)
                Text(headerDetail)
                    .foregroundStyle(.secondary)
                    .lineLimit(1)
            }
            Spacer()
        }
        .padding([.horizontal, .top], 20)
        .padding(.bottom, 12)
    }

    private var headerTitle: String {
        if editsSeveral {
            return "\(edited.count) Computers"
        }
        let name = computer.name.trimmingCharacters(in: .whitespaces)
        if !name.isEmpty {
            return name
        }
        return address.isEmpty ? "New Computer" : address
    }

    private var headerDetail: String {
        if editsSeveral {
            return "Settings start from \(computer.name)"
        }
        return address.isEmpty ? "Enter the computer's address" : HostAddress(host: address, port: computer.port).text
    }

    @ViewBuilder
    private var generalPane: some View {
        if editsSeveral {
            Section {
                TextField("Add tags", text: $tagsText, prompt: Text("Home, Work/Servers"))
            } footer: {
                Text("Saving gives all \(edited.count) computers these settings and adds the tags to each.")
                    .formFooter()
            }
        } else {
            Section {
                TextField("Address", text: $computer.address, prompt: Text("IP address or host name"))
                TextField("Port", value: $computer.port, format: .number.grouping(.never))
                TextField("Name", text: $computer.name, prompt: Text("Same as the address"))
            }
            Section {
                Picker("Icon", selection: $computer.icon) {
                    Label("Automatic", systemImage: platformIconName(computer.platform)).tag(String?.none)
                    ForEach(computerIcons, id: \.symbol) { icon in
                        Label(icon.title, systemImage: icon.symbol).tag(String?.some(icon.symbol))
                    }
                }
                TextField("Tags", text: $tagsText, prompt: Text("Home, Work/Servers"))
                Toggle("Favorite", isOn: isFavorite)
            }
            if isNew, !templates.isEmpty {
                Section {
                    Picker("Copy Settings From", selection: $templateID) {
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
        }
        Section {
            Toggle("Start sessions in observe mode", isOn: $startsObserving)
        } footer: {
            Text("Observe mode shows the remote computer without sending keys, clicks, or the clipboard. Switch it during a session with Session > Observe Only.")
                .formFooter()
        }
    }

    @ViewBuilder
    private var displayPane: some View {
        Section {
            DisplaySettingsPickers(settings: $display)
            CustomVirtualSizeFields(settings: $display)
            VirtualDisplayOptions(settings: $display)
        } footer: {
            Text("A virtual display needs a host that offers one. Sessions with other hosts show the host's monitors.")
                .formFooter()
        }
        Section {
            DisplayPresetList(settings: $display)
        } header: {
            Text("Presets")
        } footer: {
            Text("Save presets with Session > Save Current Display Layout as Preset.")
                .formFooter()
        }
    }

    @ViewBuilder
    private var videoPane: some View {
        Section {
            StreamSettingsPickers(settings: $stream, screenRate: NSScreen.main?.maximumFramesPerSecond ?? 60)
        }
        Section {
            Picker(hostsChooseCodec ? "Codec Chosen by the Host" : "Codec", selection: codec) {
                ForEach(CodecSetting.allCases, id: \.self) { codec in
                    Text(codec.title).tag(codec)
                        .disabled(!codec.isAvailable)
                }
            }
            .disabled(hostsChooseCodec)
            Picker("Color", selection: colorFormat) {
                ForEach(ColorFormatSetting.allCases, id: \.self) { format in
                    Text(format.title).tag(format)
                        .disabled(!format.isAvailable)
                }
            }
            Toggle("Color Passthrough", isOn: colorPassthrough)
                .help("Shows the remote computer's colors on this Mac's display without converting them. Use it when the remote computer manages color with this display's profile.")
        } footer: {
            Text("4:4:4 keeps colored text sharp and 10-bit removes banding, at a higher bitrate. A host that cannot encode the choice streams another codec or 4:2:0 8-bit. AV1 needs a Mac with an M3 chip or later.")
                .formFooter()
        }
    }

    @ViewBuilder
    private var soundPane: some View {
        Section {
            SoundSettingsPickers(settings: $sound)
            LabeledContent("Custom Delay") {
                HStack(spacing: 4) {
                    TextField("Custom Delay", value: soundDelay, format: .number)
                        .labelsHidden()
                        .textFieldStyle(.roundedBorder)
                        .multilineTextAlignment(.trailing)
                        .frame(width: 56)
                    Stepper("Custom Delay", value: soundDelay, in: 0...500, step: 5)
                        .labelsHidden()
                    Text("ms")
                        .foregroundStyle(.secondary)
                }
            }
            .help("From 0 to 500 ms, for a picture that trails the sound")
            .disabled(!sound.playsOnMac)
            Toggle("Mute", isOn: $sound.isMuted)
                .disabled(!sound.playsOnMac)
            Toggle("High Quality Sound", isOn: $sound.highQuality)
                .disabled(!sound.playsOnMac)
            Toggle("Low-Latency Sound", isOn: lowLatency)
                .disabled(!sound.playsOnMac)
        }
        Section {
            MicrophoneSettingsPickers(settings: $sound)
        } header: {
            Text("Microphone")
        } footer: {
            Text("The microphone reaches the remote computer while this Mac controls it. Windows computers need a virtual audio cable for it.")
                .formFooter()
        }
    }

    @ViewBuilder
    private var keyboardPane: some View {
        Section {
            Picker("Settings", selection: profileSelection) {
                Text("For This Computer").tag(SharedKeyboardProfile.ID?.none)
                ForEach(allProfiles) { profile in
                    Text(profile.name).tag(SharedKeyboardProfile.ID?.some(profile.id))
                }
            }
            if allProfiles.first(where: { $0.id == keyboardProfileID }) == nil {
                Button("Share as Profile…") {
                    profileName = ""
                    isNamingProfile = true
                }
            }
        } footer: {
            if let profile = allProfiles.first(where: { $0.id == keyboardProfileID }) {
                Text("Changes to the keyboard and mouse settings apply to every computer that uses \(profile.name).")
                    .formFooter()
            }
        }
        Section {
            Picker("Key Layout", selection: $keyboard.layout) {
                Text("Automatic").tag(Platform?.none)
                Text("Mac (Control, Option, Command)").tag(Platform?.some(.mac))
                Text("Windows (Ctrl, Win, Alt)").tag(Platform?.some(.windows))
            }
            Toggle("Convert Mac shortcuts such as Command-C", isOn: $keyboard.convertsShortcuts)
                .disabled(keyboard.layout == .windows)
            Toggle("Send Option and Command with the next key", isOn: delaysModifiers)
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
    }

    @ViewBuilder
    private var mousePane: some View {
        Section {
            ForEach(ClickModifier.allCases, id: \.self) { modifier in
                Picker("\(modifier.title)-click", selection: clickButton(for: modifier)) {
                    Text("Click with \(modifier.title)").tag(UInt16?.none)
                    Text("Right click").tag(UInt16?.some(2))
                    Text("Middle click").tag(UInt16?.some(3))
                }
            }
        } header: {
            Text("Clicks")
        }
        Section {
            Toggle("Capture the mouse when a game asks for it", isOn: capturesMouseAutomatically)
                .help("Games that turn the view with the mouse then get its motion. Control-Option-Command-G releases the mouse.")
            Toggle("Send pens and tablets as a mouse", isOn: sendsPenAsMouse)
                .help("Remote computers that take pen input otherwise receive the pressure, tilt, and eraser of the pen.")
            Toggle("Send game controllers", isOn: sendsGameControllers)
                .help("Remote computers that create game controllers receive the controllers connected to this Mac while the session window is in front.")
        }
        Section {
            Button("Restore Keyboard and Mouse Defaults") { keyboard = KeyboardSettings() }
                .disabled(keyboard == KeyboardSettings())
        }
    }

    @ViewBuilder
    private var sharingPane: some View {
        Section("Clipboard") {
            ClipboardSettingsPickers(settings: $clipboard)
        }
        Section {
            FileTransferSettingsPickers(settings: $fileTransfer)
        } header: {
            Text("File Transfer")
        } footer: {
            Text("Files cross while this Mac controls the remote computer. Send them with Session > Send Files or by dropping them on the session window.")
                .formFooter()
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
            get: { keyboard.capturesMouseAutomatically ?? true },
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

    private var lowLatency: Binding<Bool> {
        Binding(get: { sound.lowLatency ?? false }, set: { sound.lowLatency = $0 })
    }

    private var colorPassthrough: Binding<Bool> {
        Binding(get: { stream.colorPassthrough ?? false }, set: { stream.colorPassthrough = $0 })
    }

    /// The hosts said at their last sign-in that they pick the codec themselves.
    private var hostsChooseCodec: Bool {
        edited.allSatisfy { $0.hostChoosesCodec == true }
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

/// The panes of the computer editor.
private enum EditorPane: CaseIterable {
    case general
    case display
    case video
    case sound
    case keyboard
    case mouse
    case sharing

    var title: String {
        switch self {
        case .general: "General"
        case .display: "Display"
        case .video: "Video"
        case .sound: "Sound"
        case .keyboard: "Keyboard"
        case .mouse: "Mouse"
        case .sharing: "Sharing"
        }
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

/// Symbols the user can choose for a computer, with the color of the icon's background.
private let computerIcons: [(title: String, symbol: String, color: Color)] = [
    ("Desktop", "desktopcomputer", .gray),
    ("PC", "pc", .blue),
    ("Display", "display", .teal),
    ("Laptop", "laptopcomputer", .gray),
    ("Mac mini", "macmini", .gray),
    ("Mac Pro", "macpro.gen3", .gray),
    ("Server", "server.rack", .indigo),
    ("TV", "tv", .purple),
    ("Game Console", "gamecontroller", .green),
    ("Home", "house", .orange),
    ("Office", "building.2", .brown),
    ("Work", "briefcase", .brown),
    ("Studio", "paintpalette", .pink),
    ("Workshop", "hammer", .orange),
]

private extension Computer {
    var iconName: String {
        icon ?? platformIconName(platform)
    }
}

/// Whether a computer answers now, with what the list knows about it.
private struct ComputerStatus {
    let isOnline: Bool
    let description: String
}

/// A computer's symbol in white on a colored rounded square, with a green
/// dot while the computer answers.
private struct ComputerIcon: View {
    let symbol: String
    let size: CGFloat
    let status: ComputerStatus?

    var body: some View {
        RoundedRectangle(cornerRadius: size * 0.225, style: .continuous)
            .fill(color.gradient)
            .overlay {
                Image(systemName: symbol)
                    .resizable()
                    .scaledToFit()
                    .fontWeight(.medium)
                    .foregroundStyle(.white)
                    .padding(size * 0.2)
            }
            .frame(width: size, height: size)
            .overlay(alignment: .bottomTrailing) {
                if status?.isOnline == true {
                    Circle()
                        .fill(.green)
                        .overlay(Circle().strokeBorder(.background, lineWidth: max(1.5, size * 0.04)))
                        .frame(width: size * 0.34, height: size * 0.34)
                        .offset(x: size * 0.1, y: size * 0.1)
                }
            }
            .help(status?.description ?? "")
            .accessibilityElement()
            .accessibilityLabel(status?.description ?? "")
    }

    private var color: Color {
        computerIcons.first { $0.symbol == symbol }?.color ?? .gray
    }
}

/// A computer in the icon view, with a large icon, its name, and a marker
/// beside the name. A selected computer shows as in the Finder.
private struct ComputerTile<Marker: View>: View {
    let name: String
    let iconName: String
    let status: ComputerStatus?
    let isSelected: Bool
    @ViewBuilder let marker: Marker

    var body: some View {
        VStack(spacing: 4) {
            ComputerIcon(symbol: iconName, size: 56, status: status)
                .padding(8)
                .background(isSelected ? AnyShapeStyle(.quaternary) : AnyShapeStyle(.clear), in: RoundedRectangle(cornerRadius: 8, style: .continuous))
            HStack(spacing: 4) {
                Text(name)
                    .lineLimit(2)
                    .multilineTextAlignment(.center)
                    .padding(.horizontal, 4)
                    .padding(.vertical, 1)
                    .foregroundStyle(isSelected ? AnyShapeStyle(.white) : AnyShapeStyle(.primary))
                    .background(isSelected ? AnyShapeStyle(.selection) : AnyShapeStyle(.clear), in: RoundedRectangle(cornerRadius: 4, style: .continuous))
                marker
                    .labelStyle(.iconOnly)
            }
        }
        .frame(maxWidth: .infinity)
        .contentShape(Rectangle())
        .accessibilityElement(children: .combine)
        .accessibilityAddTraits(isSelected ? [.isButton, .isSelected] : .isButton)
    }
}

/// A computer with its icon, its name and address, and an accessory at the end.
private struct ComputerRow<Accessory: View>: View {
    let name: String
    /// The address, or how the list reaches the computer.
    let detail: String
    let iconName: String
    let status: ComputerStatus?
    @ViewBuilder let accessory: Accessory

    var body: some View {
        HStack(spacing: 10) {
            ComputerIcon(symbol: iconName, size: 32, status: status)
            VStack(alignment: .leading, spacing: 1) {
                Text(name)
                    .font(.headline)
                Text(verbatim: detail)
                    .font(.subheadline)
                    .foregroundStyle(.secondary)
            }
            Spacer()
            accessory
        }
        .padding(.vertical, 3)
    }
}
