// SPDX-License-Identifier: MPL-2.0

import AppKit
import os
import Synchronization

protocol FileTransferSession: AnyObject, Sendable {
    func cancelFileTransfer(transfer: FileTransferId)
}

protocol ClipboardSession: FileTransferSession {
    func setClipboardOptions(options: ClipboardOptions)
    func clipboardChanged(formats: [ClipboardData], files: [String], sensitive: Bool)
    func clipboardTypesChanged(mimes: [String], sensitive: Bool)
    func provideClipboard(sequence: UInt64, formats: [ClipboardData], files: [String])
    func clipboardFormatNeeded(sequence: UInt64, mime: String)
    func sendClipboard(formats: [ClipboardData], files: [String], sensitive: Bool)
    func getHostClipboard()
    func requestHostFiles(list: UInt64, entries: [UInt32], folder: String) -> UInt64
}

@MainActor
protocol SharingTarget: AnyObject {
    func placeHostClipboard(_ offer: HostOffer)
    func showClipboardTransfer(direction: TransferDirection, sequence: UInt64, update: ClipboardTransferUpdate)
    func placeHostFiles(of offer: HostOffer, list: HostFileList)
    func hostPastes(sequence: UInt64, mimes: [String])
    func showMessage(_ message: String)
}

/// A paste can block the main thread. Resolve data and file waits on the
/// session thread before scheduling the corresponding window updates.
protocol SharingDelegate: Sendable {
    var hostClipboard: HostClipboard { get }
    var transfers: SessionTransfers { get }
    func deliverSharing(_ action: @escaping @MainActor (any SharingTarget) -> Void)
}

extension SharingDelegate {
    func onClipboardOffer(sequence: UInt64, mimes: [String], sensitive: Bool) {
        let offer = hostClipboard.offer(sequence: sequence, mimes: mimes, isSensitive: sensitive)
        deliverSharing { $0.placeHostClipboard(offer) }
    }

    func onClipboardData(sequence: UInt64, mime: String, data: Data) {
        hostClipboard.received(data, mime: mime, sequence: sequence)
    }

    func onClipboardCancelled(sequence: UInt64) {
        hostClipboard.cancelled(sequence: sequence)
    }

    func onClipboardFiles(sequence: UInt64, files: HostFileList) {
        guard let offer = hostClipboard.receivedFiles(files, sequence: sequence) else { return }
        deliverSharing { $0.placeHostFiles(of: offer, list: files) }
    }

    func onHostFilesUnavailable(request: UInt64, message: String) {
        hostClipboard.unavailable(request: request)
        deliverSharing { $0.showMessage("The files from the host's clipboard did not arrive, because \(message).") }
    }

    func onClipboardRead(sequence: UInt64, mimes: [String]) {
        deliverSharing { $0.hostPastes(sequence: sequence, mimes: mimes) }
    }

    func onClipboardTransfer(direction: TransferDirection, sequence: UInt64, update: ClipboardTransferUpdate) {
        deliverSharing { $0.showClipboardTransfer(direction: direction, sequence: sequence, update: update) }
    }

    /// Transfers reach the app's list also after the window closed, since
    /// the end of the session ends them. Fetches of the host's clipboard
    /// files learn of their transfer at once, since a paste may be waiting for it.
    func onFileTransfer(transfer: FileTransferId, update: FileTransferUpdate) {
        hostClipboard.update(update, of: transfer)
        DispatchQueue.main.async { [transfers] in
            MainActor.assumeIsolated {
                transfers.apply(update, to: transfer)
            }
        }
    }
}

extension NSPasteboard.PasteboardType {
    /// Markers that password managers add to copied secrets, from nspasteboard.org.
    static let concealed = NSPasteboard.PasteboardType("org.nspasteboard.ConcealedType")
    static let transient = NSPasteboard.PasteboardType("org.nspasteboard.TransientType")
    /// Marks content that arrived from another device through Universal Clipboard.
    static let universalClipboard = NSPasteboard.PasteboardType("com.apple.is-remote-clipboard")
}

/// The MIME type of files on the clipboard, an encoded list of the files channel, design document 16.
let fileListMime = "application/x-desktoparc-file-list"

/// Whether DesktopArc may read the pasteboard without a paste, design document 12.
enum PasteboardAccess {
    /// Reads cause no alert.
    case allowed
    /// Reads may bring up an alert, so the Mac reads only when the remote computer pastes.
    case onPaste
    /// Paste from Other Apps is off for DesktopArc in Privacy & Security.
    case denied

    static var current: PasteboardAccess {
        guard #available(macOS 15.4, *) else { return .allowed }
        switch NSPasteboard.general.accessBehavior {
        case .alwaysAllow: return .allowed
        case .alwaysDeny: return .denied
        default: return .onPaste
        }
    }
}

/// One offer of the host's clipboard. The session thread adds its formats
/// and its file list as they arrive, and a paste on the main thread waits for them.
final class HostOffer: @unchecked Sendable {
    let sequence: UInt64
    let mimes: [String]
    let isSensitive: Bool
    private let condition = NSCondition()
    /// Guarded by the condition.
    private var formats: [String: Data] = [:]
    /// Guarded by the condition. No more formats arrive.
    private var hasEnded = false
    /// Guarded by the condition. The host's copied files, once their list arrived.
    private var fileList: HostFileList?
    /// Guarded by the condition. The pasteboard items of the copied files, in the list's order.
    private var fileItems: [NSPasteboardItem] = []
    /// Guarded by the condition. Started by the first paste of a file, or at once for a small list.
    private var fetch: HostFileFetch?

    init(sequence: UInt64, mimes: [String], isSensitive: Bool) {
        self.sequence = sequence
        self.mimes = mimes
        self.isSensitive = isSensitive
    }

    /// The host copied files, whose list arrives apart from the other formats.
    var hasFiles: Bool { mimes.contains(fileListMime) }

    /// The offered formats apart from the file list.
    var formatMimes: [String] { mimes.filter { $0 != fileListMime } }

    func add(_ data: Data, mime: String) {
        condition.withLock { formats[mime] = data }
        condition.broadcast()
    }

    func end() {
        condition.withLock { hasEnded = true }
        condition.broadcast()
    }

    /// The format's data once it arrived, nil when the transfer ended without it or the deadline passed.
    func wait(for mime: String, until deadline: Date) -> Data? {
        condition.lock()
        defer { condition.unlock() }
        while formats[mime] == nil, !hasEnded, condition.wait(until: deadline) {}
        return formats[mime]
    }

    /// Every format apart from the file list, once all arrived.
    var completeFormats: [String: Data]? {
        condition.withLock { formats.count == formatMimes.count ? formats : nil }
    }

    func setFiles(_ list: HostFileList) {
        condition.withLock { fileList = list }
    }

    func setFileItems(_ items: [NSPasteboardItem]) {
        condition.withLock { fileItems = items }
    }

    /// The position of a file's pasteboard item in the list.
    func fileIndex(of item: NSPasteboardItem) -> Int? {
        condition.withLock { fileItems.firstIndex { $0 === item } }
    }

    /// The fetch of the copied files, which the closure begins on first use once the list arrived.
    func fetch(startingWith start: (HostFileList) -> HostFileFetch) -> HostFileFetch? {
        condition.withLock {
            if fetch == nil, let fileList {
                fetch = start(fileList)
            }
            return fetch
        }
    }

    /// The fetch of the copied files, when one started.
    var startedFetch: HostFileFetch? {
        condition.withLock { fetch }
    }
}

/// Fetching the files of a host offer into a folder of the Mac's caches.
/// The session thread reports the transfer, and pastes wait for it on the main thread.
final class HostFileFetch: @unchecked Sendable {
    let folder: URL
    private let condition = NSCondition()
    /// Guarded by the condition. The transfer that brings the files, once the host started it.
    private var transfer: FileTransferId?
    /// Guarded by the condition. The fetched items, in the list's order.
    private var items: [URL]?
    /// Guarded by the condition.
    private var hasEnded = false

    init(folder: URL) {
        self.folder = folder
    }

    func started(_ transfer: FileTransferId) {
        condition.withLock { self.transfer = transfer }
    }

    /// Ends the fetch with the items that arrived, or without them.
    func end(items: [URL]?) {
        condition.withLock {
            self.items = items
            hasEnded = true
        }
        condition.broadcast()
    }

    /// The fetched items once they arrived, nil when the fetch failed or the deadline passed.
    func wait(until deadline: Date) -> [URL]? {
        condition.lock()
        defer { condition.unlock() }
        while !hasEnded, condition.wait(until: deadline) {}
        return items
    }

    /// The fetched items, nil while they are still arriving or after a failure.
    var fetchedItems: [URL]? {
        condition.withLock { items }
    }

    /// Whether the files are still on their way.
    var isRunning: Bool {
        condition.withLock { !hasEnded }
    }

    /// The transfer while it runs.
    var runningTransfer: FileTransferId? {
        condition.withLock { hasEnded ? nil : transfer }
    }
}

/// The host's current clipboard offer and the fetches of its files, shared
/// between the session thread and the main thread.
final class HostClipboard: Sendable {
    private struct Fetches {
        /// Fetches whose transfer has not started, by the number of their request.
        var byRequest: [UInt64: HostFileFetch] = [:]
        var byTransfer: [FileTransferId: HostFileFetch] = [:]
    }

    private static let logger = Logger(subsystem: "org.desktoparc.client", category: "clipboard")

    /// Holds the folders of fetched host files. The app empties it when it starts.
    static let cacheFolder = FileManager.default.urls(for: .cachesDirectory, in: .userDomainMask)[0]
        .appending(path: Bundle.main.bundleIdentifier ?? "DesktopArc", directoryHint: .isDirectory)
        .appending(path: "Host Clipboard Files", directoryHint: .isDirectory)

    private let current = Mutex<HostOffer?>(nil)
    private let fetches = Mutex(Fetches())

    /// Removes the host files of earlier runs.
    static func removeCachedFiles() {
        removeFolder(cacheFolder)
    }

    /// Starts a new offer and ends the previous one.
    func offer(sequence: UInt64, mimes: [String], isSensitive: Bool) -> HostOffer {
        let offer = HostOffer(sequence: sequence, mimes: mimes, isSensitive: isSensitive)
        let previous = current.withLock { current in
            defer { current = offer }
            return current
        }
        previous?.end()
        return offer
    }

    func received(_ data: Data, mime: String, sequence: UInt64) {
        offer(sequence)?.add(data, mime: mime)
    }

    /// The offer's file list arrived. Returns the offer while it is the current one.
    func receivedFiles(_ list: HostFileList, sequence: UInt64) -> HostOffer? {
        let offer = offer(sequence)
        offer?.setFiles(list)
        return offer
    }

    func cancelled(sequence: UInt64) {
        offer(sequence)?.end()
    }

    /// Asks the session for every entry of the list, into a new folder of the caches.
    func fetch(_ list: HostFileList, session: any ClipboardSession) -> HostFileFetch {
        let folder = Self.cacheFolder.appending(path: UUID().uuidString, directoryHint: .isDirectory)
        let fetch = HostFileFetch(folder: folder)
        // The lock stays held across the request, so the session's answer finds the fetch.
        fetches.withLock { fetches in
            let request = session.requestHostFiles(
                list: list.list,
                entries: Array(0..<list.entryCount),
                folder: folder.path(percentEncoded: false)
            )
            if request == 0 {
                fetch.end(items: nil)
            } else {
                fetches.byRequest[request] = fetch
            }
        }
        return fetch
    }

    /// Follows a transfer on the session's thread, for the fetch it may belong to.
    func update(_ update: FileTransferUpdate, of transfer: FileTransferId) {
        let fetch: HostFileFetch? = fetches.withLock { fetches in
            if case .started(_, _, _, let request?) = update, transfer.direction == .fromHost,
               let fetch = fetches.byRequest.removeValue(forKey: request) {
                fetches.byTransfer[transfer] = fetch
                return fetch
            }
            switch update {
            case .finished, .cancelled, .failed:
                return fetches.byTransfer.removeValue(forKey: transfer)
            case .started, .progress:
                return fetches.byTransfer[transfer]
            }
        }
        guard let fetch else { return }
        switch update {
        case .started:
            fetch.started(transfer)
        case .progress:
            break
        case .finished(let paths):
            fetch.end(items: paths.map { URL(fileURLWithPath: $0) })
        case .cancelled, .failed:
            fetch.end(items: nil)
            Self.removeFolder(fetch.folder)
        }
    }

    /// The host could not answer a request for its files.
    func unavailable(request: UInt64) {
        fetches.withLock { $0.byRequest.removeValue(forKey: request) }?.end(items: nil)
    }

    /// Deletes a folder of fetched host files, when it exists.
    static func removeFolder(_ folder: URL) {
        guard FileManager.default.fileExists(atPath: folder.path(percentEncoded: false)) else { return }
        do {
            try FileManager.default.removeItem(at: folder)
        } catch {
            logger.error("Fetched host files were not removed: \(error.localizedDescription, privacy: .public)")
        }
    }

    private func offer(_ sequence: UInt64) -> HostOffer? {
        current.withLock { $0 }.flatMap { $0.sequence == sequence ? $0 : nil }
    }
}

/// Shares the Mac's pasteboard with the host of one session, design document 12.
///
/// It watches the pasteboard's change count. A change becomes an offer with
/// the content when DesktopArc may read the pasteboard freely, and an offer
/// with types only otherwise, which the Mac reads when the host pastes.
/// Host offers go on the pasteboard at once as promised types, whose data
/// a paste waits for.
///
/// Copied files cross as their names and a file list, design document 16.
/// The host's files go on the pasteboard as one item per copied item, whose
/// file URL the Mac provides once it fetched the files from the host.
@MainActor
final class ClipboardSharing: NSObject {
    private nonisolated static let logger = Logger(subsystem: "org.desktoparc.client", category: "clipboard")
    private static let pollInterval: TimeInterval = 0.5
    /// How long a paste waits for the host's data.
    private nonisolated static let pasteTimeout: TimeInterval = 10
    /// How long a paste waits for the host's files.
    private nonisolated static let filePasteTimeout: TimeInterval = 60
    /// The pasteboard types of each MIME type on the clipboard channel.
    private nonisolated static let pasteboardTypes: [(mime: String, types: [NSPasteboard.PasteboardType])] = [
        ("text/plain", [.string]),
        ("text/html", [.html]),
        ("text/rtf", [.rtf]),
        // Some Mac apps read only TIFF.
        ("image/png", [.png, .tiff]),
    ]

    /// Tells the user about pastes of host files that did not work out.
    var onMessage: ((String) -> Void)?

    private let pasteboard: NSPasteboard
    private let session: any ClipboardSession
    private let host: HostClipboard
    private var settings: ClipboardSettings
    private var fileSettings: FileTransferSettings
    private var timer: Timer?
    /// The change count the last poll saw. The first poll offers the content that is there at the start.
    private var seenChangeCount = -1
    /// The change count after this session put the host's offer on the pasteboard.
    private var placedChangeCount: Int?
    /// The host's offer on the pasteboard, which pastes read on any thread.
    private let placed = Mutex<HostOffer?>(nil)
    /// The change count of the content this session offered by types only.
    private var offeredChangeCount: Int?

    init(session: any ClipboardSession, host: HostClipboard, settings: ClipboardSettings, fileSettings: FileTransferSettings,
         pasteboard: NSPasteboard = .general) {
        self.pasteboard = pasteboard
        self.session = session
        self.host = host
        self.settings = settings
        self.fileSettings = fileSettings
        super.init()
        Self.logger.notice("Pasteboard access \(String(describing: PasteboardAccess.current), privacy: .public)")
        timer = Timer.scheduledTimer(withTimeInterval: Self.pollInterval, repeats: true) { [weak self] _ in
            MainActor.assumeIsolated { self?.poll() }
        }
    }

    func setSettings(_ settings: ClipboardSettings) {
        self.settings = settings
        session.setClipboardOptions(options: settings.options)
    }

    /// Applies to the next copy on either side. The window controller hands the session its file options.
    func setFileSettings(_ settings: FileTransferSettings) {
        fileSettings = settings
    }

    /// Stops watching the pasteboard when the session ends. Host content
    /// that arrived in full stays on the pasteboard without the session,
    /// with the host's files when they were fetched.
    func stop() {
        timer?.invalidate()
        timer = nil
        guard let placed = placed.withLock({ $0 }) else { return }
        placed.end()
        guard pasteboard.changeCount == placedChangeCount, let formats = placed.completeFormats else { return }
        let files = placed.startedFetch?.fetchedItems ?? []
        let items = (0..<max(files.count, 1)).map { _ in NSPasteboardItem() }
        for (mime, data) in formats {
            for type in Self.types(of: mime) {
                Self.set(data, as: type, on: items[0])
            }
        }
        for (item, url) in zip(items, files) {
            item.setString(url.absoluteString, forType: .fileURL)
        }
        write(items, isSensitive: placed.isSensitive)
        self.placed.withLock { $0 = nil }
    }

    // MARK: - Mac to host

    private func poll() {
        let changeCount = pasteboard.changeCount
        guard changeCount != seenChangeCount else { return }
        seenChangeCount = changeCount
        guard changeCount != placedChangeCount, settings.direction.sendsToHost else { return }
        let types = pasteboard.types ?? []
        if types.contains(.universalClipboard), !UserDefaults.standard.bool(forKey: AppSettings.sharesUniversalClipboard) {
            return
        }
        let mimes = offeredMimes(of: types)
        guard !mimes.isEmpty else { return }
        let isSensitive = types.contains(.concealed) || types.contains(.transient)
        switch PasteboardAccess.current {
        case .allowed:
            session.clipboardChanged(formats: read(mimes), files: readFiles(mimes), sensitive: isSensitive)
        case .onPaste:
            offeredChangeCount = changeCount
            session.clipboardTypesChanged(mimes: mimes, sensitive: isSensitive)
        case .denied:
            break
        }
    }

    /// The host pastes formats of an offer with types only. Content that
    /// changed since the offer is gone, which the host learns from an empty answer.
    func hostPastes(sequence: UInt64, mimes: [String]) {
        let isUnchanged = pasteboard.changeCount == offeredChangeCount
        session.provideClipboard(
            sequence: sequence,
            formats: isUnchanged ? read(mimes) : [],
            files: isUnchanged ? readFiles(mimes) : []
        )
    }

    /// Sends the Mac's clipboard once, also when sharing to the host is off.
    func sendToHost() {
        let types = pasteboard.types ?? []
        let isSensitive = types.contains(.concealed) || types.contains(.transient)
        let mimes = offeredMimes(of: types)
        session.sendClipboard(formats: read(mimes), files: readFiles(mimes), sensitive: isSensitive)
    }

    /// The MIME types of the pasteboard's content. Copied files cross as
    /// their names, and as a file list while files may go to the host.
    private func offeredMimes(of types: [NSPasteboard.PasteboardType]) -> [String] {
        guard types.contains(.fileURL) else { return Self.mimes(of: types) }
        let names = types.contains(.string) ? ["text/plain"] : []
        return names + (fileSettings.direction.sendsToHost ? [fileListMime] : [])
    }

    private func read(_ mimes: [String]) -> [ClipboardData] {
        mimes.compactMap { mime in
            let data: Data? = switch mime {
            case "text/plain": pasteboard.string(forType: .string).map { Data($0.utf8) }
            case "text/html": pasteboard.string(forType: .html).map { Data($0.utf8) }
            case "text/rtf": pasteboard.data(forType: .rtf)
            case "image/png": pasteboard.data(forType: .png) ?? pasteboard.data(forType: .tiff)
                .flatMap { NSBitmapImageRep(data: $0)?.representation(using: .png, properties: [:]) }
            default: nil
            }
            return data.map { ClipboardData(mime: mime, data: $0) }
        }
    }

    /// The paths of the copied files, when the MIME types include the file list.
    private func readFiles(_ mimes: [String]) -> [String] {
        guard mimes.contains(fileListMime) else { return [] }
        let urls = pasteboard.readObjects(forClasses: [NSURL.self], options: [.urlReadingFileURLsOnly: true]) as? [URL]
        return (urls ?? []).map { $0.path(percentEncoded: false) }
    }

    private static func mimes(of types: [NSPasteboard.PasteboardType]) -> [String] {
        pasteboardTypes.filter { !Set($0.types).isDisjoint(with: types) }.map(\.mime)
    }

    // MARK: - Host to Mac

    /// Puts the host's offer on the pasteboard as promised types. Their data
    /// arrives in the background, and a paste that comes first waits for it.
    /// Copied files wait for their list while files may come from the host.
    func place(_ offer: HostOffer) {
        replacePlaced(with: offer)
        guard !offer.hasFiles || !fileSettings.direction.receivesFromHost else { return }
        let item = NSPasteboardItem()
        item.setDataProvider(self, forTypes: offer.formatMimes.flatMap(Self.types(of:)))
        write([item], isSensitive: offer.isSensitive)
    }

    /// Puts the host's copied files on the pasteboard, one item per copied
    /// item, with the other formats on the first. A list within the size
    /// limit arrives in the background, and a larger one when an app reads it.
    func placeFiles(of offer: HostOffer, list: HostFileList) {
        guard placed.withLock({ $0 }) === offer, fileSettings.direction.receivesFromHost else { return }
        let items = list.names.indices.map { index in
            let item = NSPasteboardItem()
            let formats = index == 0 ? offer.formatMimes.flatMap(Self.types(of:)) : []
            item.setDataProvider(self, forTypes: [.fileURL] + formats)
            return item
        }
        offer.setFileItems(items)
        if list.totalBytes <= settings.options.maxFormatBytes {
            _ = fetch(of: offer)
        }
        write(items, isSensitive: offer.isSensitive)
    }

    /// Takes the host's latest clipboard once, also when sharing to the Mac is off.
    func getFromHost() {
        session.getHostClipboard()
    }

    /// Makes the offer the one pastes read. The files of the previous offer
    /// leave the caches, and a fetch that still runs is cancelled, which removes its folder.
    private func replacePlaced(with offer: HostOffer) {
        let previous = placed.withLock { placed in
            defer { placed = offer }
            return placed
        }
        guard let fetch = previous?.startedFetch else { return }
        if let transfer = fetch.runningTransfer {
            session.cancelFileTransfer(transfer: transfer)
        } else if !fetch.isRunning {
            HostClipboard.removeFolder(fetch.folder)
        }
    }

    /// Replaces the pasteboard's content. Secrets keep their markers, so
    /// clipboard managers on the Mac leave them alone too.
    private func write(_ items: [NSPasteboardItem], isSensitive: Bool) {
        if isSensitive {
            items[0].setData(Data(), forType: .concealed)
            items[0].setData(Data(), forType: .transient)
        }
        pasteboard.clearContents()
        pasteboard.writeObjects(items)
        placedChangeCount = pasteboard.changeCount
    }

    private nonisolated func fetch(of offer: HostOffer) -> HostFileFetch? {
        offer.fetch { [host, session] list in host.fetch(list, session: session) }
    }

    private static func types(of mime: String) -> [NSPasteboard.PasteboardType] {
        pasteboardTypes.first { $0.mime == mime }?.types ?? []
    }

    /// Puts data of a MIME type on the item as a pasteboard type, converting text and images.
    private nonisolated static func set(_ data: Data, as type: NSPasteboard.PasteboardType, on item: NSPasteboardItem) {
        switch type {
        case .string, .html:
            item.setString(String(decoding: data, as: UTF8.self), forType: type)
        case .tiff:
            if let tiff = NSBitmapImageRep(data: data)?.tiffRepresentation {
                item.setData(tiff, forType: .tiff)
            }
        default:
            item.setData(data, forType: type)
        }
    }
}

extension ClipboardSharing: NSPasteboardItemDataProvider {
    /// An app pastes a promised type. The host's data arrives on the
    /// session's thread, so the wait for it works on any thread.
    nonisolated func pasteboard(
        _ pasteboard: NSPasteboard?,
        item: NSPasteboardItem,
        provideDataForType type: NSPasteboard.PasteboardType
    ) {
        guard let offer = placed.withLock({ $0 }) else { return }
        if type == .fileURL {
            provideFile(of: offer, item: item)
            return
        }
        guard let mime = Self.pasteboardTypes.first(where: { $0.types.contains(type) })?.mime else { return }
        session.clipboardFormatNeeded(sequence: offer.sequence, mime: mime)
        guard let data = offer.wait(for: mime, until: .now + Self.pasteTimeout) else {
            Self.logger.notice("The host's \(mime, privacy: .public) did not arrive for a paste")
            return
        }
        Self.set(data, as: type, on: item)
    }

    /// Provides the file URL of a copied item once the host's files arrived.
    /// A paste that outlasts the wait gets nothing, and the fetch goes on
    /// for the next paste.
    private nonisolated func provideFile(of offer: HostOffer, item: NSPasteboardItem) {
        guard let index = offer.fileIndex(of: item), let fetch = fetch(of: offer) else { return }
        guard let items = fetch.wait(until: .now + Self.filePasteTimeout) else {
            Self.logger.notice("The host's files did not arrive for a paste")
            if fetch.isRunning {
                DispatchQueue.main.async { [weak self] in
                    MainActor.assumeIsolated {
                        self?.onMessage?("The files from the host are still arriving. Paste again once Window > File Transfers lists them as finished.")
                    }
                }
            }
            return
        }
        item.setString(items[index].absoluteString, forType: .fileURL)
    }
}
