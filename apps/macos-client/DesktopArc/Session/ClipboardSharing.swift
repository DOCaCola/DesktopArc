// SPDX-License-Identifier: MPL-2.0

import AppKit
import os
import Synchronization

extension NSPasteboard.PasteboardType {
    /// Markers that password managers add to copied secrets, from nspasteboard.org.
    static let concealed = NSPasteboard.PasteboardType("org.nspasteboard.ConcealedType")
    static let transient = NSPasteboard.PasteboardType("org.nspasteboard.TransientType")
    /// Marks content that arrived from another device through Universal Clipboard.
    static let universalClipboard = NSPasteboard.PasteboardType("com.apple.is-remote-clipboard")
}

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
/// as they arrive, and a paste on the main thread waits for them.
final class HostOffer: @unchecked Sendable {
    let sequence: UInt64
    let mimes: [String]
    let isSensitive: Bool
    private let condition = NSCondition()
    /// Guarded by the condition.
    private var formats: [String: Data] = [:]
    /// Guarded by the condition. No more formats arrive.
    private var hasEnded = false

    init(sequence: UInt64, mimes: [String], isSensitive: Bool) {
        self.sequence = sequence
        self.mimes = mimes
        self.isSensitive = isSensitive
    }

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

    /// Every format, once all arrived.
    var completeFormats: [String: Data]? {
        condition.withLock { formats.count == mimes.count ? formats : nil }
    }
}

/// The host's current clipboard offer, shared between the session thread and the main thread.
final class HostClipboard: Sendable {
    private let current = Mutex<HostOffer?>(nil)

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

    func cancelled(sequence: UInt64) {
        offer(sequence)?.end()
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
@MainActor
final class ClipboardSharing: NSObject {
    private nonisolated static let logger = Logger(subsystem: "org.desktoparc.client", category: "clipboard")
    private static let pollInterval: TimeInterval = 0.5
    /// How long a paste waits for the host's data.
    private nonisolated static let pasteTimeout: TimeInterval = 10
    /// The pasteboard types of each MIME type on the clipboard channel.
    private nonisolated static let pasteboardTypes: [(mime: String, types: [NSPasteboard.PasteboardType])] = [
        ("text/plain", [.string]),
        ("text/html", [.html]),
        ("text/rtf", [.rtf]),
        // Some Mac apps read only TIFF.
        ("image/png", [.png, .tiff]),
    ]

    private let pasteboard = NSPasteboard.general
    private let session: ClientSession
    private let host: HostClipboard
    private var settings: ClipboardSettings
    private var timer: Timer?
    /// The change count the last poll saw. The first poll offers the content that is there at the start.
    private var seenChangeCount = -1
    /// The change count after this session put the host's offer on the pasteboard.
    private var placedChangeCount: Int?
    /// The host's offer on the pasteboard, which pastes read on any thread.
    private let placed = Mutex<HostOffer?>(nil)
    /// The change count of the content this session offered by types only.
    private var offeredChangeCount: Int?

    init(session: ClientSession, host: HostClipboard, settings: ClipboardSettings) {
        self.session = session
        self.host = host
        self.settings = settings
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

    /// Stops watching the pasteboard when the session ends. Host content
    /// that arrived in full stays on the pasteboard without the session.
    func stop() {
        timer?.invalidate()
        timer = nil
        guard let placed = placed.withLock({ $0 }) else { return }
        placed.end()
        guard pasteboard.changeCount == placedChangeCount, let formats = placed.completeFormats else { return }
        let item = NSPasteboardItem()
        for (mime, data) in formats {
            for type in Self.types(of: mime) {
                Self.set(data, as: type, on: item)
            }
        }
        write(item, isSensitive: placed.isSensitive)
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
        let mimes = Self.mimes(of: types)
        guard !mimes.isEmpty else { return }
        let isSensitive = types.contains(.concealed) || types.contains(.transient)
        switch PasteboardAccess.current {
        case .allowed:
            session.clipboardChanged(formats: read(mimes), sensitive: isSensitive)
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
        let formats = pasteboard.changeCount == offeredChangeCount ? read(mimes) : []
        session.provideClipboard(sequence: sequence, formats: formats)
    }

    /// Sends the Mac's clipboard once, also when sharing to the host is off.
    func sendToHost() {
        let types = pasteboard.types ?? []
        let isSensitive = types.contains(.concealed) || types.contains(.transient)
        session.sendClipboard(formats: read(Self.mimes(of: types)), sensitive: isSensitive)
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

    private static func mimes(of types: [NSPasteboard.PasteboardType]) -> [String] {
        pasteboardTypes.filter { !Set($0.types).isDisjoint(with: types) }.map(\.mime)
    }

    // MARK: - Host to Mac

    /// Puts the host's offer on the pasteboard as promised types. Their data
    /// arrives in the background, and a paste that comes first waits for it.
    func place(_ offer: HostOffer) {
        let item = NSPasteboardItem()
        item.setDataProvider(self, forTypes: offer.mimes.flatMap(Self.types(of:)))
        write(item, isSensitive: offer.isSensitive)
        placed.withLock { $0 = offer }
    }

    /// Takes the host's latest clipboard once, also when sharing to the Mac is off.
    func getFromHost() {
        session.getHostClipboard()
    }

    /// Replaces the pasteboard's content. Secrets keep their markers, so
    /// clipboard managers on the Mac leave them alone too.
    private func write(_ item: NSPasteboardItem, isSensitive: Bool) {
        if isSensitive {
            item.setData(Data(), forType: .concealed)
            item.setData(Data(), forType: .transient)
        }
        pasteboard.clearContents()
        pasteboard.writeObjects([item])
        placedChangeCount = pasteboard.changeCount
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
        guard let offer = placed.withLock({ $0 }),
              let mime = Self.pasteboardTypes.first(where: { $0.types.contains(type) })?.mime
        else {
            return
        }
        session.clipboardFormatNeeded(sequence: offer.sequence, mime: mime)
        guard let data = offer.wait(for: mime, until: .now + Self.pasteTimeout) else {
            Self.logger.notice("The host's \(mime, privacy: .public) did not arrive for a paste")
            return
        }
        Self.set(data, as: type, on: item)
    }
}
