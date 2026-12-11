// SPDX-License-Identifier: MPL-2.0

import Foundation
import MetricKit
import os

/// Keeps the crash reports that macOS hands the app at its next start
/// after a crash, when the user opted in, so Help > Save Diagnostic Log
/// adds them. Reports leave the Mac only in a log the user attaches.
final class CrashReports: NSObject, MXMetricManagerSubscriber, Sendable {
    static let shared = CrashReports()
    /// Diagnostic logs add this many of the latest reports.
    static let reportLimit = 5
    private static let logger = Logger(subsystem: "org.desktoparc.client", category: "crashes")

    static var folder: URL {
        URL.applicationSupportDirectory.appending(path: "DesktopArc/Crash Reports")
    }

    func start() {
        MXMetricManager.shared.add(self)
    }

    func didReceive(_ payloads: [MXDiagnosticPayload]) {
        guard UserDefaults.standard.bool(forKey: AppSettings.keepsCrashReports) else { return }
        for payload in payloads where !(payload.crashDiagnostics ?? []).isEmpty {
            let name = "\(payload.timeStampEnd.formatted(.iso8601)).json".replacingOccurrences(of: ":", with: "-")
            do {
                try FileManager.default.createDirectory(at: Self.folder, withIntermediateDirectories: true)
                try payload.jsonRepresentation().write(to: Self.folder.appending(path: name), options: .atomic)
                Self.logger.notice("Kept a crash report from \(payload.timeStampEnd, privacy: .public)")
            } catch {
                Self.logger.error("A crash report could not be kept: \(error, privacy: .public)")
            }
        }
    }

    /// The latest reports as JSON text, the newest first.
    static func latest() throws -> [(name: String, text: String)] {
        guard FileManager.default.fileExists(atPath: folder.path) else { return [] }
        let names = try FileManager.default.contentsOfDirectory(atPath: folder.path).filter { $0.hasSuffix(".json") }
        return try names.sorted(by: >).prefix(reportLimit).map { name in
            (name, try String(contentsOf: folder.appending(path: name), encoding: .utf8))
        }
    }
}
