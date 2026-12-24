// SPDX-License-Identifier: MPL-2.0

import AppKit
import SwiftUI

/// Saves a log in the selected folder without replacing an existing file.
enum HostLogExport {
    static func save(name: String, text: String, in folder: URL) throws {
        guard name.hasPrefix("arc-host.log") || name.hasPrefix("arc-agent.log"),
              !name.contains(where: { "/\\:\0".contains($0) }) else {
            throw CocoaError(.fileWriteInvalidFileName)
        }
        try Data(text.utf8).write(to: folder.appendingPathComponent(name), options: .withoutOverwriting)
    }
}

/// A file transfer in either direction, as the transfers window lists it.
@MainActor
@Observable
final class FileTransferItem: Identifiable {
    enum State: Equatable {
        case running
        case finished
        case cancelled
        case failed(String)
    }

    let id = UUID()
    let transfer: FileTransferId
    let names: [String]
    let totalBytes: UInt64
    /// Symbolic links inside the folders sent to the host, which stay behind.
    let skipped: [String]
    /// The transfer brings files on the clipboard that an app on the other side pastes.
    let isClipboard: Bool
    @ObservationIgnored let owner: SessionTransfers
    var bytes: UInt64 = 0
    var state = State.running
    /// The items that arrived, for a finished transfer from the host.
    var receivedItems: [URL] = []
    /// Bytes per second, smoothed over the progress reports.
    var bytesPerSecond: Double?
    @ObservationIgnored private var lastProgress: (date: Date, bytes: UInt64)?

    init(
        transfer: FileTransferId,
        names: [String],
        totalBytes: UInt64,
        skipped: [String],
        isClipboard: Bool,
        owner: SessionTransfers
    ) {
        self.transfer = transfer
        self.names = names
        self.totalBytes = totalBytes
        self.skipped = skipped
        self.isClipboard = isClipboard
        self.owner = owner
    }

    var computerName: String { owner.computerName }
    var isIncoming: Bool { transfer.direction == .fromHost }

    /// The first item's name, with the number of the others.
    var title: String {
        names.count > 1 ? "\(names[0]) and \(names.count - 1) more" : names.first ?? "Empty transfer"
    }

    /// Time until the rest arrives at the current speed.
    var secondsLeft: Double? {
        guard let bytesPerSecond, bytesPerSecond > 0 else { return nil }
        return Double(totalBytes - bytes) / bytesPerSecond
    }

    fileprivate func progressed(to bytes: UInt64) {
        let now = Date()
        if let lastProgress, now > lastProgress.date {
            let speed = Double(bytes - lastProgress.bytes) / now.timeIntervalSince(lastProgress.date)
            bytesPerSecond = bytesPerSecond.map { $0 * 0.7 + speed * 0.3 } ?? speed
        }
        lastProgress = (now, bytes)
        self.bytes = bytes
    }

    func cancel() {
        owner.session?.cancelFileTransfer(transfer: transfer)
    }
}

/// The transfers of all sessions, newest first. It lives as long as the
/// app, because sessions report how their transfers ended after their window closed.
@MainActor
@Observable
final class FileTransferList {
    private(set) var items: [FileTransferItem] = []

    var hasEnded: Bool { items.contains { $0.state != .running } }

    fileprivate func apply(_ update: FileTransferUpdate, to transfer: FileTransferId, from owner: SessionTransfers) -> FileTransferItem? {
        if case .started(let names, let totalBytes, let skipped, let request) = update {
            let item = FileTransferItem(
                transfer: transfer,
                names: names,
                totalBytes: totalBytes,
                skipped: skipped,
                isClipboard: request != nil,
                owner: owner
            )
            items.insert(item, at: 0)
            return item
        }
        guard let item = items.first(where: { $0.owner === owner && $0.transfer == transfer }) else { return nil }
        switch update {
        case .started:
            break
        case .progress(let bytes, _):
            item.progressed(to: bytes)
        case .finished(let paths):
            item.bytes = item.totalBytes
            item.receivedItems = paths.map { URL(fileURLWithPath: $0) }
            item.state = .finished
        case .cancelled:
            item.state = .cancelled
        case .failed(let message):
            item.state = .failed(message)
        }
        return item
    }

    func removeEnded() {
        items.removeAll { $0.state != .running }
    }

    fileprivate func hasRunning(from owner: SessionTransfers) -> Bool {
        items.contains { $0.owner === owner && $0.state == .running }
    }
}

/// One session's part of the transfer list.
@MainActor
final class SessionTransfers {
    let computerName: String
    /// Cancels transfers while the session runs.
    weak var session: (any FileTransferSession)?
    /// The session window shows what happened, while it is open.
    var onUpdate: ((FileTransferItem, FileTransferUpdate) -> Void)?
    private let list: FileTransferList

    init(computerName: String, list: FileTransferList) {
        self.computerName = computerName
        self.list = list
    }

    var hasRunning: Bool { list.hasRunning(from: self) }

    func apply(_ update: FileTransferUpdate, to transfer: FileTransferId) {
        if let item = list.apply(update, to: transfer, from: self) {
            onUpdate?(item, update)
        }
    }
}

/// The window that lists the transfers of all sessions.
@MainActor
final class FileTransfersWindowController: NSWindowController {
    init(list: FileTransferList) {
        let window = NSWindow(contentViewController: NSHostingController(rootView: FileTransfersView(list: list)))
        window.title = "File Transfers"
        window.setContentSize(NSSize(width: 520, height: 340))
        window.setFrameAutosaveName("File Transfers")
        super.init(window: window)
    }

    @available(*, unavailable)
    required init?(coder: NSCoder) {
        fatalError("init(coder:) is not used")
    }
}

private struct FileTransfersView: View {
    let list: FileTransferList

    var body: some View {
        VStack(spacing: 0) {
            if list.items.isEmpty {
                ContentUnavailableView(
                    "No File Transfers",
                    systemImage: "arrow.up.arrow.down",
                    description: Text("Send files with Session > Send Files… or by dropping them on a session window.")
                )
            } else {
                // New transfers go first, and the list keeps its scroll
                // position on the rows it showed, so it scrolls to a new one.
                ScrollViewReader { proxy in
                    List(list.items) { item in
                        FileTransferRow(item: item)
                    }
                    .onChange(of: list.items.first?.id) { _, newest in
                        if let newest {
                            proxy.scrollTo(newest, anchor: .top)
                        }
                    }
                }
            }
            Divider()
            HStack {
                Spacer()
                Button("Clear") { list.removeEnded() }
                    .disabled(!list.hasEnded)
            }
            .padding(8)
        }
        .frame(minWidth: 400, minHeight: 220)
    }
}

private struct FileTransferRow: View {
    let item: FileTransferItem

    var body: some View {
        HStack(spacing: 10) {
            Image(systemName: icon)
                .font(.title2)
                .foregroundStyle(.secondary)
            VStack(alignment: .leading, spacing: 3) {
                Text(item.title)
                    .lineLimit(1)
                    .truncationMode(.middle)
                if item.state == .running {
                    ProgressView(value: Double(item.bytes), total: Double(max(item.totalBytes, 1)))
                }
                Text(detail)
                    .font(.callout)
                    .foregroundStyle(isFailed ? .red : .secondary)
                    .lineLimit(2)
                if !item.skipped.isEmpty {
                    Text(item.skipped.count == 1 ? "1 symbolic link stayed behind" : "\(item.skipped.count) symbolic links stayed behind")
                        .font(.callout)
                        .foregroundStyle(.secondary)
                        .help(item.skipped.joined(separator: "\n"))
                }
            }
            Spacer()
            switch item.state {
            case .running:
                Button("Cancel", systemImage: "xmark.circle.fill", action: item.cancel)
                    .labelStyle(.iconOnly)
                    .buttonStyle(.borderless)
                    .help("Cancel the transfer")
            case .finished where item.isIncoming && !item.isClipboard:
                Button("Show in Finder", systemImage: "magnifyingglass.circle.fill") {
                    NSWorkspace.shared.activateFileViewerSelecting(item.receivedItems)
                }
                .labelStyle(.iconOnly)
                .buttonStyle(.borderless)
                .help("Show in Finder")
            default:
                EmptyView()
            }
        }
        .padding(.vertical, 4)
    }

    private var isFailed: Bool {
        if case .failed = item.state { true } else { false }
    }

    private var icon: String {
        switch (item.isClipboard, item.isIncoming) {
        case (true, _): "doc.on.clipboard"
        case (false, true): "arrow.down.circle"
        case (false, false): "arrow.up.circle"
        }
    }

    private var detail: String {
        let direction = switch (item.isClipboard, item.isIncoming) {
        case (true, true): "Pasted from \(item.computerName)"
        case (true, false): "Pasted on \(item.computerName)"
        case (false, true): "From \(item.computerName)"
        case (false, false): "To \(item.computerName)"
        }
        let total = Self.size(item.totalBytes)
        switch item.state {
        case .running:
            var parts = ["\(direction), \(Self.size(item.bytes)) of \(total)"]
            if let speed = item.bytesPerSecond {
                parts.append("\(Self.size(UInt64(speed)))/s")
            }
            if let seconds = item.secondsLeft {
                let left = Duration.seconds(seconds.rounded(.up))
                parts.append("\(left.formatted(.units(allowed: [.hours, .minutes, .seconds], width: .wide, maximumUnitCount: 2))) left")
            }
            return parts.joined(separator: ", ")
        case .finished:
            return "\(direction), \(total)"
        case .cancelled:
            return "\(direction), cancelled"
        case .failed(let message):
            return "\(direction), failed because \(message)"
        }
    }

    private static func size(_ bytes: UInt64) -> String {
        ByteCountFormatter.string(fromByteCount: Int64(bytes), countStyle: .file)
    }
}
