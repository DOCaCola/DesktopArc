// SPDX-License-Identifier: MPL-2.0
import AppKit

private struct ClipboardReceiver: SharingDelegate {
    let hostClipboard: HostClipboard
    let transfers: SessionTransfers
    let target: PasteTarget

    func deliverSharing(_ action: @escaping @MainActor (any SharingTarget) -> Void) {
        MainActor.assumeIsolated { action(target) }
    }
}

@MainActor
private final class PasteTarget: SharingTarget {
    var sharing: ClipboardSharing?
    var placed: HostOffer?
    func placeHostClipboard(_ offer: HostOffer) {
        placed = offer
        sharing?.place(offer)
    }
    func placeHostFiles(of offer: HostOffer, list: HostFileList) { sharing?.placeFiles(of: offer, list: list) }
    func hostPastes(sequence: UInt64, mimes: [String]) { sharing?.hostPastes(sequence: sequence, mimes: mimes) }
    func showMessage(_ message: String) { preconditionFailure(message) }
    func showClipboardTransfer(direction: TransferDirection, sequence: UInt64, update: ClipboardTransferUpdate) {
        precondition(direction == .fromHost && sequence == 5)
    }
}

enum SharingFixture {
    @MainActor
    static func check() throws {
        let host = HostClipboard()
        let transfers = FileTransferList()
        let owner = SessionTransfers(computerName: "Fixture", list: transfers)
        let target = PasteTarget()
        let receiver = ClipboardReceiver(hostClipboard: host, transfers: owner, target: target)
        let session = try StreamSession(decoders: [DecoderFormat(codec: .h264, format: .yuv420Bit8)],
                                        sharing: receiver, onState: { _ in })
        precondition(session.feedbackStats.transport_feedback.rejected == 0)
        let settings = ClipboardSettings(direction: .both, syncsSensitive: true, sizeLimitMegabytes: 8)
        let saved = try JSONDecoder().decode(ClipboardSettings.self, from: JSONEncoder().encode(settings))
        precondition(saved == settings && saved.options.maxFormatBytes == 8 * 1024 * 1024)
        session.setClipboardOptions(options: saved.options)
        session.setFileOptions(options: FileOptions(sendToHost: true, receiveFromHost: true, receiveFolder: "/tmp"))
        let board = NSPasteboard.withUniqueName()
        defer { board.releaseGlobally() }
        let sharing = ClipboardSharing(session: session, host: host, settings: saved,
                                       fileSettings: FileTransferSettings(), pasteboard: board)
        target.sharing = sharing
        defer { target.sharing = nil }
        SharingEvent.offer(sequence: 4, mimes: ["text/plain", "text/html", "image/png"], sensitive: true)
            .deliver(to: receiver)
        let offer = target.placed!
        let data = Data("private 日本語".utf8)
        host.received(data, mime: "text/plain", sequence: 3)
        precondition(offer.wait(for: "text/plain", until: .distantPast) == nil)
        let bitmap = NSBitmapImageRep(bitmapDataPlanes: nil, pixelsWide: 2, pixelsHigh: 1, bitsPerSample: 8,
            samplesPerPixel: 4, hasAlpha: true, isPlanar: false, colorSpaceName: .deviceRGB,
            bytesPerRow: 8, bitsPerPixel: 32)!
        bitmap.setColor(.red, atX: 0, y: 0)
        bitmap.setColor(.blue, atX: 1, y: 0)
        let png = bitmap.representation(using: .png, properties: [:])!
        DispatchQueue.global().async {
            for format in [ClipboardData(mime: "text/plain", data: data),
                           ClipboardData(mime: "text/html", data: Data("<p>host</p>".utf8)),
                           ClipboardData(mime: "image/png", data: png)] {
                SharingEvent.data(sequence: 4, format: format).deliver(to: receiver)
            }
        }
        precondition(board.string(forType: .string) == "private 日本語")
        precondition(board.string(forType: .html) == "<p>host</p>")
        precondition(board.data(forType: .png) == png)
        precondition(NSBitmapImageRep(data: board.data(forType: .tiff)!)?.pixelsWide == 2)
        precondition(board.types?.contains(.concealed) == true && board.types?.contains(.transient) == true)
        sharing.sendToHost()
        sharing.stop()
        precondition(board.string(forType: .string) == "private 日本語")
        let pending = host.offer(sequence: 5, mimes: ["image/png"], isSensitive: false)
        SharingEvent.clipboard(.fromHost, 5, .cancelled).deliver(to: receiver)
        precondition(pending.wait(for: "image/png", until: .now.addingTimeInterval(1)) == nil)
        let list = HostFileList(list: 1, names: ["file"], entryCount: 1, totalBytes: 4)
        let fetch = host.fetch(list, session: session)
        precondition(!fetch.isRunning && fetch.fetchedItems == nil)
        precondition(!session.sendFiles(paths: ["/tmp/ignored-before-grant"]))

        owner.session = session
        let id = FileTransferId(direction: .fromHost, number: 2)
        owner.apply(.started(names: list.names, totalBytes: 4, skipped: [], request: 1), to: id)
        owner.apply(.progress(bytes: 3, totalBytes: 4), to: id)
        precondition(owner.hasRunning && transfers.items[0].bytes == 3 && transfers.items[0].isClipboard)
        owner.apply(.cancelled, to: id)
        precondition(!owner.hasRunning && transfers.items[0].state == .cancelled)

        let record = RecordedStates()
        let events = StreamEvents { record.receive($0) }
        var contents: [UInt8] = [65, 0, 66]
        withExtendedLifetime(events) {
            let callbacks = events.callbacks()
            "image/png".withCString { name in
                contents.withUnsafeBufferPointer { bytes in
                    var message = ArcSharingEvent()
                    message.kind = ARC_CLIP_DATA
                    message.number = 91
                    message.format = ArcClipboardEntry(mime: name, bytes: bytes.baseAddress, count: bytes.count)
                    callbacks.sharing(callbacks.context, &message)
                }
            }
        }
        contents[0] = 0
        guard case let .sharing(.data(number, format))? = record.snapshot().first else {
            preconditionFailure("Missing clipboard data")
        }
        precondition(number == 91 && format.mime == "image/png" && format.data == Data([65, 0, 66]))
    }
}
