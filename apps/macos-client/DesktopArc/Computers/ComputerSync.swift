// SPDX-License-Identifier: MPL-2.0

import Foundation
import Observation
import os
import CoreServices

/// The computer list as Macs share it through the sync file. Pairings,
/// connection dates, and presence dates stay on each Mac, and passwords
/// stay in each Mac's keychain.
struct SyncedComputers: Codable, Equatable {
    var version = 1
    var computers: [Computer]
    var keyboardProfiles: [SharedKeyboardProfile]
    /// When computers and keyboard profiles were deleted, by their IDs.
    var deletions: [String: Date]

    /// How long a deletion is kept, so a Mac that syncs within that time removes the item too.
    private static let deletionLifetime: TimeInterval = 90 * 24 * 60 * 60

    /// Combines two lists item by item. The later change of an item wins,
    /// and a deletion removes an item unless the item changed after it.
    /// Items keep the order of `self`, followed by the new items of `other`.
    func merged(with other: SyncedComputers) -> SyncedComputers {
        let oldest = Date.now.addingTimeInterval(-Self.deletionLifetime)
        let deletions = self.deletions.merging(other.deletions, uniquingKeysWith: max).filter { $0.value > oldest }
        return SyncedComputers(
            computers: Self.merge(computers, other.computers, modified: \.modified, deletions: deletions),
            keyboardProfiles: Self.merge(keyboardProfiles, other.keyboardProfiles, modified: \.modified, deletions: deletions),
            deletions: deletions
        )
    }

    private static func merge<Item: Identifiable>(
        _ items: [Item],
        _ otherItems: [Item],
        modified: KeyPath<Item, Date?>,
        deletions: [String: Date]
    ) -> [Item] where Item.ID == UUID {
        var merged = items
        for item in otherItems {
            if let index = merged.firstIndex(where: { $0.id == item.id }) {
                if item[keyPath: modified] ?? .distantPast > merged[index][keyPath: modified] ?? .distantPast {
                    merged[index] = item
                }
            } else {
                merged.append(item)
            }
        }
        return merged.filter { item in
            guard let deleted = deletions[item.id.uuidString] else { return true }
            return item[keyPath: modified] ?? .distantPast > deleted
        }
    }

    /// The file's content, with items in the order of their IDs so that two
    /// Macs with the same list write the same bytes.
    func fileData() -> Data {
        var sorted = self
        sorted.computers.sort { $0.id.uuidString < $1.id.uuidString }
        sorted.keyboardProfiles.sort { $0.id.uuidString < $1.id.uuidString }
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
        // Encoding plain strings, numbers, and dates cannot fail.
        return try! encoder.encode(sorted)
    }
}

/// Where the computer list syncs.
enum SyncLocation: String, CaseIterable {
    case off
    /// A DesktopArc folder in iCloud Drive.
    case iCloudDrive
    /// A folder the user chose, for example in a file sync service.
    case folder

    static var current: SyncLocation {
        SyncLocation(rawValue: UserDefaults.standard.string(forKey: AppSettings.syncLocation)!)!
    }

    var title: String {
        switch self {
        case .off: "Off"
        case .iCloudDrive: "iCloud Drive"
        case .folder: "A folder"
        }
    }
}

/// Syncs the computer list with other Macs through a file in iCloud Drive
/// or in a folder the user chose. Each Mac merges the file with its own list
/// after every change on either side and writes the result back.
@MainActor
@Observable
final class ComputerSync {
    private static let logger = Logger(subsystem: "org.desktoparc.client", category: "sync")
    private static let fileName = "DesktopArc Computers.json"
    /// Changes in quick succession, such as a session's sign-in, sync once.
    private static let delay = Duration.seconds(1)

    /// The last sync that went through.
    private(set) var lastSync: Date?
    /// Why the last sync failed, nil after a sync that went through.
    private(set) var problem: String?
    @ObservationIgnored private let store: ComputerStore
    @ObservationIgnored private var file: URL?
    @ObservationIgnored private var folderWatch: FolderWatch?
    @ObservationIgnored private var pendingSync: Task<Void, Never>?

    init(store: ComputerStore) {
        self.store = store
        store.onChange = { [weak self] in self?.scheduleSync() }
        restart()
    }

    /// The sync file for the current settings, nil while sync is off.
    static var fileURL: URL? {
        switch SyncLocation.current {
        case .off:
            return nil
        case .iCloudDrive:
            return FileManager.default.homeDirectoryForCurrentUser
                .appending(path: "Library/Mobile Documents/com~apple~CloudDocs/DesktopArc")
                .appending(path: fileName)
        case .folder:
            let folder = UserDefaults.standard.string(forKey: AppSettings.syncFolder)!
            return folder.isEmpty ? nil : URL(filePath: folder).appending(path: fileName)
        }
    }

    /// Follows a change of the sync settings and syncs at once.
    func restart() {
        pendingSync?.cancel()
        folderWatch?.stop()
        folderWatch = nil
        file = nil
        lastSync = nil
        problem = nil
        guard let url = Self.fileURL else { return }
        file = url
        do {
            try FileManager.default.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
        } catch {
            problem = error.localizedDescription
            return
        }
        // Sync services write the file without file coordination, so the
        // file system's events tell about their changes.
        folderWatch = FolderWatch(folder: url.deletingLastPathComponent()) { [weak self] in self?.scheduleSync() }
        sync()
    }

    private func scheduleSync() {
        guard file != nil else { return }
        pendingSync?.cancel()
        pendingSync = Task { [weak self] in
            do {
                try await Task.sleep(for: Self.delay)
            } catch {
                return
            }
            self?.sync()
        }
    }

    private func sync() {
        guard let file else { return }
        do {
            let fileData = try Self.read(file)
            var synced = store.synced
            if let fileData {
                synced = synced.merged(with: try JSONDecoder().decode(SyncedComputers.self, from: fileData))
            }
            store.applySynced(synced)
            let data = synced.fileData()
            if data != fileData {
                try Self.write(data, to: file)
                Self.logger.notice("Wrote \(synced.computers.count) computers to the sync file")
            }
            lastSync = .now
            problem = nil
        } catch {
            Self.logger.error("Sync failed: \(error, privacy: .public)")
            problem = error.localizedDescription
        }
    }

    /// The file's content, nil while there is no file yet. File coordination
    /// keeps iCloud Drive from replacing the file during the read.
    private static func read(_ file: URL) throws -> Data? {
        var coordinationError: NSError?
        var result: Result<Data?, Error> = .success(nil)
        NSFileCoordinator().coordinate(readingItemAt: file, options: [], error: &coordinationError) { url in
            result = Result {
                FileManager.default.fileExists(atPath: url.path) ? try Data(contentsOf: url) : nil
            }
        }
        if let coordinationError {
            throw coordinationError
        }
        return try result.get()
    }

    private static func write(_ data: Data, to file: URL) throws {
        var coordinationError: NSError?
        var result: Result<Void, Error> = .success(())
        NSFileCoordinator().coordinate(writingItemAt: file, options: .forReplacing, error: &coordinationError) { url in
            result = Result { try data.write(to: url, options: .atomic) }
        }
        if let coordinationError {
            throw coordinationError
        }
        try result.get()
    }
}

/// Reports changes to the files of a folder, on the main queue, until it stops.
@MainActor
private final class FolderWatch {
    private let onChange: @MainActor () -> Void
    private var stream: FSEventStreamRef?

    init(folder: URL, onChange: @escaping @MainActor () -> Void) {
        self.onChange = onChange
        var context = FSEventStreamContext(
            version: 0,
            info: Unmanaged.passUnretained(self).toOpaque(),
            retain: nil,
            release: nil,
            copyDescription: nil
        )
        let callback: FSEventStreamCallback = { _, info, _, _, _, _ in
            let watch = Unmanaged<FolderWatch>.fromOpaque(info!).takeUnretainedValue()
            // The stream runs on the main queue.
            MainActor.assumeIsolated { watch.onChange() }
        }
        let stream = FSEventStreamCreate(
            nil,
            callback,
            &context,
            [folder.path] as CFArray,
            FSEventStreamEventId(kFSEventStreamEventIdSinceNow),
            0.5,
            FSEventStreamCreateFlags(kFSEventStreamCreateFlagFileEvents)
        )!
        FSEventStreamSetDispatchQueue(stream, .main)
        FSEventStreamStart(stream)
        self.stream = stream
    }

    /// The stream refers to the watch without retaining it, so the owner
    /// stops it before letting go of the watch.
    func stop() {
        guard let stream else { return }
        FSEventStreamStop(stream)
        FSEventStreamInvalidate(stream)
        FSEventStreamRelease(stream)
        self.stream = nil
    }
}
