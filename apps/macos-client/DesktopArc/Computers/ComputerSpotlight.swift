// SPDX-License-Identifier: MPL-2.0

import CoreSpotlight
import os
import UniformTypeIdentifiers

/// Saved computers in Spotlight, so a search for a computer's name, address,
/// or tag connects to it.
@MainActor
enum ComputerSpotlight {
    private static let domain = "org.desktoparc.computers"
    private static let logger = Logger(subsystem: "org.desktoparc.client", category: "computers")

    /// What Spotlight shows of a computer, to skip changes it does not show.
    private struct Entry: Equatable {
        let id: UUID
        let name: String
        let address: String
        let tags: [String]
    }

    private static var indexed: [Entry]?

    /// Replaces the index with these computers when what Spotlight shows changed.
    static func index(_ computers: [Computer]) {
        let entries = computers.map { computer in
            Entry(
                id: computer.id,
                name: computer.name,
                address: HostAddress(host: computer.address, port: computer.port).text,
                tags: computer.tags ?? []
            )
        }
        guard entries != indexed else { return }
        indexed = entries
        Task {
            let items = entries.map { entry in
                let attributes = CSSearchableItemAttributeSet(contentType: .item)
                attributes.title = entry.name
                attributes.contentDescription = "DesktopArc computer at \(entry.address)"
                attributes.keywords = entry.tags + [entry.address, "DesktopArc"]
                return CSSearchableItem(uniqueIdentifier: entry.id.uuidString, domainIdentifier: domain, attributeSet: attributes)
            }
            do {
                let index = CSSearchableIndex.default()
                try await index.deleteSearchableItems(withDomainIdentifiers: [domain])
                try await index.indexSearchableItems(items)
            } catch {
                logger.error("Spotlight did not take the computer list: \(error)")
            }
        }
    }

    /// The saved computer of a Spotlight result the user opened.
    static func computerID(in activity: NSUserActivity) -> UUID? {
        guard activity.activityType == CSSearchableItemActionType,
              let identifier = activity.userInfo?[CSSearchableItemActivityIdentifier] as? String
        else {
            return nil
        }
        return UUID(uuidString: identifier)
    }
}
