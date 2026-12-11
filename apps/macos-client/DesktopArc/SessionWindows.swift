// SPDX-License-Identifier: MPL-2.0

import AppKit

/// Keeps the open session and stream capture windows alive until they close.
@MainActor
final class SessionWindows {
    private var controllers: [NSWindowController] = []

    func connect(to computer: Computer, onSignedIn: @escaping (Computer) -> Void) {
        let controller = SessionWindowController(computer: computer, onSignedIn: onSignedIn)
        controller.onClose = { [weak self, weak controller] in
            self?.controllers.removeAll { $0 === controller }
        }
        controllers.append(controller)
        controller.showWindow(nil)
    }

    func openStreamCapture() {
        let panel = NSOpenPanel()
        panel.message = "Choose an H.264 or HEVC stream in Annex B format (.h264, .264, .h265, .265, .hevc)."
        guard panel.runModal() == .OK, let url = panel.url else { return }
        do {
            let controller = try StreamCaptureWindowController(url: url)
            controller.onClose = { [weak self, weak controller] in
                self?.controllers.removeAll { $0 === controller }
            }
            controllers.append(controller)
            controller.showWindow(nil)
        } catch {
            NSAlert(error: error).runModal()
        }
    }
}
