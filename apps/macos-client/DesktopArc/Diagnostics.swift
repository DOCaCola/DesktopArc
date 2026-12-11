// SPDX-License-Identifier: MPL-2.0

import AppKit
import OSLog
import UniformTypeIdentifiers

/// The app's log of this run and the crash reports the user chose to
/// keep, saved as a text file the user attaches to a bug report.
@MainActor
enum Diagnostics {
    private static let subsystem = "org.desktoparc.client"

    static func saveLog() {
        let panel = NSSavePanel()
        panel.nameFieldStringValue = "DesktopArc Log \(Date.now.formatted(.iso8601.year().month().day())).txt"
        panel.allowedContentTypes = [.plainText]
        guard panel.runModal() == .OK, let url = panel.url else { return }
        do {
            try report().write(to: url, atomically: true, encoding: .utf8)
        } catch {
            NSAlert(error: error).runModal()
        }
    }

    /// The app and system versions, every log entry of the app since it
    /// started, then the latest crash reports.
    private static func report() throws -> String {
        let bundle = Bundle.main
        let version = bundle.object(forInfoDictionaryKey: "CFBundleShortVersionString") as! String
        let build = bundle.object(forInfoDictionaryKey: "CFBundleVersion") as! String
        var lines = [
            "DesktopArc \(version) (\(build))",
            "macOS \(ProcessInfo.processInfo.operatingSystemVersionString) on \(hardwareModel)",
            "",
        ]
        let store = try OSLogStore(scope: .currentProcessIdentifier)
        let entries = try store.getEntries(matching: NSPredicate(format: "subsystem == %@", subsystem))
        for case let entry as OSLogEntryLog in entries {
            let time = entry.date.formatted(.iso8601.time(includingFractionalSeconds: true))
            lines.append("\(time) [\(entry.category)] \(entry.composedMessage)")
        }
        for report in try CrashReports.latest() {
            lines += ["", "Crash report \(report.name)", report.text]
        }
        return lines.joined(separator: "\n") + "\n"
    }

    /// For example "Mac15,6".
    private static var hardwareModel: String {
        var size = 0
        sysctlbyname("hw.model", nil, &size, nil, 0)
        var model = [CChar](repeating: 0, count: size)
        sysctlbyname("hw.model", &model, &size, nil, 0)
        return String(decoding: model.prefix { $0 != 0 }.map(UInt8.init), as: UTF8.self)
    }
}
