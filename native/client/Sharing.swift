// SPDX-License-Identifier: MPL-2.0
import Foundation

struct ClipboardOptions: Sendable {
    let sendToHost, receiveFromHost: Bool
    let maxFormatBytes: UInt64
    let syncSensitive: Bool
}

struct ClipboardData: Hashable, Sendable {
    let mime: String
    let data: Data
}

struct FileOptions: Sendable {
    let sendToHost, receiveFromHost: Bool
    let receiveFolder: String
}

enum TransferDirection: Hashable, Sendable { case toHost, fromHost }
struct FileTransferId: Hashable, Sendable {
    let direction: TransferDirection
    let number: UInt64
}

struct HostFileList: Sendable {
    let list: UInt64
    let names: [String]
    let entryCount: UInt32
    let totalBytes: UInt64
}

enum FileTransferUpdate: Sendable {
    case started(names: [String], totalBytes: UInt64, skipped: [String], request: UInt64?)
    case progress(bytes: UInt64, totalBytes: UInt64)
    case finished(paths: [String])
    case cancelled
    case failed(message: String)
}

enum ClipboardTransferUpdate: Sendable {
    case progress(mimes: [String], bytes: UInt64, totalBytes: UInt64)
    case finished
    case cancelled
}

private extension ArcStrings {
    var copied: [String] {
        UnsafeBufferPointer(start: values, count: count).map { String(cString: $0!) }
    }
}

enum SharingEvent: Sendable {
    case offer(sequence: UInt64, mimes: [String], sensitive: Bool)
    case data(sequence: UInt64, format: ClipboardData)
    case read(sequence: UInt64, mimes: [String])
    case files(sequence: UInt64, list: HostFileList)
    case clipboard(TransferDirection, UInt64, ClipboardTransferUpdate)
    case transfer(FileTransferId, FileTransferUpdate)
    case unavailable(request: UInt64, message: String)
    case error(String)

    func deliver(to delegate: any SharingDelegate) {
        switch self {
        case let .offer(sequence, mimes, sensitive):
            delegate.onClipboardOffer(sequence: sequence, mimes: mimes, sensitive: sensitive)
        case let .data(sequence, format):
            delegate.onClipboardData(sequence: sequence, mime: format.mime, data: format.data)
        case let .read(sequence, mimes):
            delegate.onClipboardRead(sequence: sequence, mimes: mimes)
        case let .files(sequence, list):
            delegate.onClipboardFiles(sequence: sequence, files: list)
        case let .clipboard(direction, sequence, update):
            if direction == .fromHost, case .cancelled = update {
                delegate.onClipboardCancelled(sequence: sequence)
            }
            delegate.onClipboardTransfer(direction: direction, sequence: sequence, update: update)
        case let .transfer(id, update):
            delegate.onFileTransfer(transfer: id, update: update)
        case let .unavailable(request, message):
            delegate.onHostFilesUnavailable(request: request, message: message)
        case let .error(message):
            delegate.deliverSharing { $0.showMessage(message) }
        }
    }

    init(_ event: ArcSharingEvent) {
        let direction: TransferDirection = event.receiving ? .fromHost : .toHost
        let id = FileTransferId(direction: direction, number: event.number)
        switch event.kind {
        case ARC_CLIP_OFFER:
            self = .offer(sequence: event.number, mimes: event.names.copied, sensitive: event.sensitive)
        case ARC_CLIP_DATA:
            let entry = event.format
            let bytes = Data(UnsafeBufferPointer(start: entry.bytes, count: entry.count))
            self = .data(sequence: event.number, format: ClipboardData(mime: String(cString: entry.mime), data: bytes))
        case ARC_CLIP_READ:
            self = .read(sequence: event.number, mimes: event.names.copied)
        case ARC_CLIP_FILES:
            self = .files(sequence: event.number, list: HostFileList(list: event.list, names: event.names.copied,
                entryCount: event.entry_count, totalBytes: event.total))
        case ARC_CLIP_PROGRESS:
            self = .clipboard(direction, event.number, .progress(mimes: event.names.copied,
                bytes: event.bytes, totalBytes: event.total))
        case ARC_CLIP_FINISHED:
            self = .clipboard(direction, event.number, .finished)
        case ARC_CLIP_CANCELLED:
            self = .clipboard(direction, event.number, .cancelled)
        case ARC_FILE_STARTED:
            self = .transfer(id, .started(names: event.names.copied, totalBytes: event.total,
                skipped: event.skipped.copied, request: event.request == 0 ? nil : event.request))
        case ARC_FILE_PROGRESS:
            self = .transfer(id, .progress(bytes: event.bytes, totalBytes: event.total))
        case ARC_FILE_FINISHED:
            self = .transfer(id, .finished(paths: event.names.copied))
        case ARC_FILE_CANCELLED:
            self = .transfer(id, .cancelled)
        case ARC_FILE_FAILED:
            self = .transfer(id, .failed(message: String(cString: event.message)))
        case ARC_FILE_UNAVAILABLE:
            self = .unavailable(request: event.request, message: String(cString: event.message))
        case ARC_SHARING_ERROR:
            self = .error(String(cString: event.message))
        default: preconditionFailure("Unknown sharing event")
        }
    }
}

private func withPaths<T>(_ paths: [String], _ use: (ArcStrings) -> T) -> T {
    var storage: [CChar] = []
    let offsets = paths.map { path in
        let start = storage.count
        storage.append(contentsOf: path.utf8CString)
        return start
    }
    return storage.withUnsafeBufferPointer { bytes in
        offsets.map { bytes.baseAddress?.advanced(by: $0) }.withUnsafeBufferPointer {
            use(ArcStrings(values: $0.baseAddress, count: $0.count))
        }
    }
}

// Pin each format until the native copy takes ownership. There are at most
// four pasteboard types and one file-list type. Paths use a separate buffer.
private func withFormats<T>(_ formats: [ClipboardData], _ use: (UnsafeBufferPointer<ArcClipboardEntry>) -> T) -> T {
    var entries: [ArcClipboardEntry] = []
    func append(_ index: Int) -> T {
        if index == formats.count {
            return entries.withUnsafeBufferPointer { use($0) }
        }
        let format = formats[index]
        return format.mime.withCString { name in
            format.data.withUnsafeBytes { bytes in
                entries.append(ArcClipboardEntry(mime: name, bytes: bytes.bindMemory(to: UInt8.self).baseAddress,
                                                 count: bytes.count))
                return append(index + 1)
            }
        }
    }
    return append(0)
}

extension StreamSession: ClipboardSession {
    func setClipboardOptions(options: ClipboardOptions) {
        arc_stream_clipboard_settings(handle, options.sendToHost, options.receiveFromHost,
                                      options.maxFormatBytes, options.syncSensitive)
    }

    func setFileOptions(options: FileOptions) {
        arc_stream_file_settings(handle, options.sendToHost, options.receiveFromHost, options.receiveFolder)
    }

    private func copy(_ kind: ArcCopyKind, sequence: UInt64 = 0, formats: [ClipboardData],
                      files: [String], sensitive: Bool) {
        withFormats(formats) { entries in
            withPaths(files) { paths in
                _ = arc_stream_copy(handle, kind, sequence, entries.baseAddress, entries.count, paths, sensitive)
            }
        }
    }

    func clipboardChanged(formats: [ClipboardData], files: [String], sensitive: Bool) {
        copy(ARC_COPY_CHANGED, formats: formats, files: files, sensitive: sensitive)
    }

    func clipboardTypesChanged(mimes: [String], sensitive: Bool) {
        copy(ARC_COPY_TYPES, formats: mimes.map { ClipboardData(mime: $0, data: Data()) },
             files: [], sensitive: sensitive)
    }

    func provideClipboard(sequence: UInt64, formats: [ClipboardData], files: [String]) {
        copy(ARC_COPY_READ, sequence: sequence, formats: formats, files: files, sensitive: false)
    }

    func sendClipboard(formats: [ClipboardData], files: [String], sensitive: Bool) {
        copy(ARC_COPY_ONCE, formats: formats, files: files, sensitive: sensitive)
    }

    func getHostClipboard() {
        _ = arc_stream_get_clipboard(handle)
    }

    func clipboardFormatNeeded(sequence: UInt64, mime: String) {
        _ = arc_stream_need_format(handle, sequence, mime)
    }

    func cancelFileTransfer(transfer: FileTransferId) {
        _ = arc_stream_cancel_file(handle, transfer.number, transfer.direction == .fromHost)
    }

    @discardableResult
    func sendFiles(paths: [String]) -> Bool {
        withPaths(paths) { arc_stream_send_files(handle, $0) }
    }

    func requestHostFiles(list: UInt64, entries: [UInt32], folder: String) -> UInt64 {
        entries.withUnsafeBufferPointer {
            arc_stream_fetch_files(handle, list, $0.baseAddress, $0.count, folder)
        }
    }
}
