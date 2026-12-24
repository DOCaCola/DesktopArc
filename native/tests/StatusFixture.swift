// SPDX-License-Identifier: MPL-2.0
import AppKit

enum StatusFixture {
    @MainActor
    static func check() throws {
        let manager = FileManager.default
        let folder = manager.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        try manager.createDirectory(at: folder, withIntermediateDirectories: false)
        defer { try? manager.removeItem(at: folder) }
        try HostLogExport.save(name: "arc-agent.log", text: "original", in: folder)
        for name in ["arc-agent.log", "arc-agent.log/../new", "../arc-host.log", "settings"] {
            do {
                try HostLogExport.save(name: name, text: "other", in: folder)
                preconditionFailure("Replaced a file or accepted an invalid log name")
            } catch let error as CocoaError {
                precondition(error.code == .fileWriteFileExists || error.code == .fileWriteInvalidFileName)
            }
        }
        let original = try String(contentsOf: folder.appendingPathComponent("arc-agent.log"), encoding: .utf8)
        precondition(original == "original")

        let record = RecordedStates()
        let events = StreamEvents { record.receive($0) }
        var pixels: [UInt8] = [255, 0, 0, 1]
        var mask: [UInt8] = [128]
        withExtendedLifetime(events) {
            let cb = events.callbacks()
            let context = cb.context
            pixels.withUnsafeBufferPointer { color in
                mask.withUnsafeBufferPointer { inversion in
                    var image = ArcCursorShape(width: 1, height: 1, hotspot_x: 0, hotspot_y: 0,
                        scale_percent: 100, argb: color.baseAddress, mask: inversion.baseAddress, mask_size: 1)
                    cb.cursor(context, 1, &image)
                }
            }
            cb.cursor(context, 1, nil)
            cb.cursor_position(context, 0, 1, 2, true)
            "Visitor".withCString { text in
                var participant = ArcParticipant(id: 5, name: text, device_name: text,
                    role: ARC_VIEWER, owns_input: false, is_you: true)
                cb.participants(context, &participant, 1)
                var report = ArcStreamReport()
                report.encoder = text
                report.arrival_p50_us = 145
                var route = ArcMediaRoute(local_address: text, remote_address: text, protocol: text,
                    relayed: true, server: text, relay_protocol: text)
                withUnsafePointer(to: &route) { pointer in
                    report.route = pointer
                    cb.statistics(context, &report)
                }
                pixels.withUnsafeBufferPointer { bytes in
                    cb.host_log(context, text, 400, bytes.baseAddress, bytes.count)
                }
            }
            cb.partner_pointer(context, 3, 0, 4, 5, false)
            cb.end_warning(context, ARC_IDLE_TIMEOUT, 30, true)
            cb.interrupted(context, true)
            "Log unavailable".withCString { cb.host_error(context, $0) }
            "Locked".withCString { cb.console_result(context, false, $0) }
        }
        pixels[0] = 0
        mask[0] = 0
        let states = record.snapshot()
        guard states.count == 11, case let .cursor(shape) = states[0],
              case .cursorHash(1) = states[1], case let .cursorPosition(position) = states[2],
              case let .participants(list) = states[3], case let .statistics(stats) = states[4],
              case let .hostLog(name, size, text) = states[5],
              case let .partnerPointer(pointer) = states[6],
              case .endWarning(.idleTimeout, 30, true) = states[7], case .interrupted(true) = states[8],
              case .hostError("Log unavailable") = states[9],
              case .consoleSignInResult(false, "Locked") = states[10] else {
            preconditionFailure("Session updates lost or out of order")
        }
        precondition(shape.argb == [255, 0, 0, 1] && shape.inversionMask == [128])
        precondition(position.visible && position.x == 1 && position.y == 2)
        precondition(list.count == 1 && list[0].name == "Visitor" && list[0].isYou && list[0].role == .viewer)
        precondition(stats.arrivalP50Us == 145 && stats.route?.relay?.server == "Visitor")
        precondition(name == "Visitor" && size == 400 && text == "\u{fffd}\0\0\u{1}")
        precondition(pointer.participant == 3 && !pointer.visible)

        var cache = CursorShapeCache()
        func sample(_ hash: UInt64) -> CursorShape {
            CursorShape(hash: hash, width: 1, height: 1, hotspot: .zero, scalePercent: 100,
                        argb: [255, 1, 2, 3], inversionMask: [])
        }
        for hash in 1...64 { precondition(cache.insert(sample(UInt64(hash))) == nil) }
        precondition(cache.insert(shape) == nil)
        precondition(cache.insert(sample(65)) == 2)
        precondition(cache[2] == nil && cache[1]?.argb == shape.argb)
        let view = SharedPointersView(frame: .zero)
        view.partners[pointer.participant] = .init(position: .zero, name: list[0].name, participant: 3)
        precondition(view.partners[3]?.name == "Visitor")
    }
}
