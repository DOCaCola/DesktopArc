// SPDX-License-Identifier: MPL-2.0

import Foundation

/// The computers that the sidebar of the computer list selects.
enum ComputerFilter: Hashable {
    case all
    case favorites
    case recent
    /// Computers with a session that connects or is connected.
    case connected
    case nearby
    /// Saved computers that do not answer on the local network.
    case offline
    /// Computers of the broker account.
    case account
    /// A tag together with the tags nested in it, so Work includes Work/Servers.
    case tag(String)

    /// The name of the filter in the sidebar and in the window's title.
    var title: String {
        switch self {
        case .all: "All Computers"
        case .favorites: "Favorites"
        case .recent: "Recent"
        case .connected: "Connected"
        case .nearby: "Nearby"
        case .offline: "Offline"
        case .account: "Account"
        case .tag(let path): (path as NSString).lastPathComponent
        }
    }

    @MainActor
    func includes(_ computer: Computer, nearby: NearbyComputers, account: AccountModel, sessions: SessionWindows) -> Bool {
        switch self {
        case .all: true
        case .favorites: computer.isFavorite == true
        case .recent: computer.lastConnected != nil
        case .connected: sessions.activity(of: computer.id) != nil
        case .nearby: nearby.host(matching: computer) != nil
        case .offline: nearby.host(matching: computer) == nil
        case .account: account.host(matching: computer) != nil
        case .tag(let tag): (computer.tags ?? []).contains { $0 == tag || $0.hasPrefix(tag + "/") }
        }
    }

    /// Nearby hosts that are not in the computer list show under All and Nearby.
    var includesUnsavedHosts: Bool {
        self == .all || self == .nearby
    }

    /// Hosts of the account that are not in the computer list show under All and Account.
    var includesAccountHosts: Bool {
        self == .all || self == .account
    }

    /// Filters that need the local network browser.
    var needsNearbyComputers: Bool {
        self == .nearby || self == .offline
    }
}

/// A tag in the sidebar with the tags nested in it.
struct TagNode: Identifiable, Hashable {
    /// The whole tag, such as "Work/Servers".
    let path: String
    /// The last part of the tag, such as "Servers".
    let name: String
    /// Nil for a tag without nested tags, so the sidebar shows no disclosure triangle.
    let children: [TagNode]?

    var id: String { path }

    /// The tree of the tags, with a node for every level, sorted by name.
    static func tree(of tags: some Sequence<String>) -> [TagNode] {
        var paths: Set<String> = []
        for tag in tags {
            let parts = tag.split(separator: "/")
            for index in parts.indices {
                paths.insert(parts[...index].joined(separator: "/"))
            }
        }
        return nodes(below: nil, in: paths)
    }

    private static func nodes(below parent: String?, in paths: Set<String>) -> [TagNode] {
        let prefix = parent.map { $0 + "/" } ?? ""
        return paths
            .filter { $0.hasPrefix(prefix) && !$0.dropFirst(prefix.count).contains("/") }
            .sorted { $0.localizedStandardCompare($1) == .orderedAscending }
            .map { path in
                let children = nodes(below: path, in: paths)
                return TagNode(path: path, name: String(path.dropFirst(prefix.count)), children: children.isEmpty ? nil : children)
            }
    }

    /// Tags as the user types them, separated by commas, without empty parts.
    static func tags(parsing text: String) -> [String] {
        var tags: [String] = []
        for part in text.split(separator: ",") {
            let tag = part.split(separator: "/")
                .map { $0.trimmingCharacters(in: .whitespaces) }
                .filter { !$0.isEmpty }
                .joined(separator: "/")
            if !tag.isEmpty, !tags.contains(tag) {
                tags.append(tag)
            }
        }
        return tags
    }
}

/// The order of the computer list.
enum ComputerSort: String, CaseIterable {
    case name
    case lastConnected
    case address

    var title: String {
        switch self {
        case .name: "Name"
        case .lastConnected: "Last Connected"
        case .address: "Address"
        }
    }

    /// Computers in this order, and by name where the order has no preference.
    func sorted(_ computers: [Computer]) -> [Computer] {
        computers.sorted { first, second in
            switch self {
            case .lastConnected where first.lastConnected != second.lastConnected:
                // Computers never connected to come last.
                return (first.lastConnected ?? .distantPast) > (second.lastConnected ?? .distantPast)
            case .address where first.address != second.address:
                return first.address.localizedStandardCompare(second.address) == .orderedAscending
            default:
                return first.name.localizedStandardCompare(second.name) == .orderedAscending
            }
        }
    }
}
