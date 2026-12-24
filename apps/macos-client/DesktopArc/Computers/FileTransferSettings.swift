// SPDX-License-Identifier: MPL-2.0

import SwiftUI

extension AppSettings {
    /// The folder that receives files from remote computers.
    static var fileReceiveFolderURL: URL {
        let path = UserDefaults.standard.string(forKey: fileReceiveFolder)!
        return path.isEmpty ? URL.downloadsDirectory : URL(fileURLWithPath: path, isDirectory: true)
    }
}

/// The file transfer settings of a computer, design document 16. The host
/// owner's settings can restrict them further.
struct FileTransferSettings: Codable, Hashable {
    var direction = SharingDirection.both

    /// The options for a session, which receives into the folder the app's settings name.
    var options: FileOptions {
        FileOptions(
            sendToHost: direction.sendsToHost,
            receiveFromHost: direction.receivesFromHost,
            receiveFolder: AppSettings.fileReceiveFolderURL.path(percentEncoded: false)
        )
    }
}

/// The control for the file transfer settings, a submenu in a menu and a
/// pop-up button in a form.
struct FileTransferSettingsPickers: View {
    @Binding var settings: FileTransferSettings

    var body: some View {
        Picker("File Transfer", selection: $settings.direction) {
            ForEach(SharingDirection.allCases, id: \.self) { direction in
                Text(direction.title).tag(direction)
            }
        }
    }
}
