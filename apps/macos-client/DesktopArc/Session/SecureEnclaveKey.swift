// SPDX-License-Identifier: MPL-2.0

import CryptoKit
import Foundation

/// This Mac's device key, design document 06. The private key stays in the
/// Secure Enclave, and the app keeps the key's data representation, which
/// only this Mac's Secure Enclave can use, in its Application Support folder.
final class SecureEnclaveKey: PlatformKey {
    private let key: SecureEnclave.P256.Signing.PrivateKey

    private init(key: SecureEnclave.P256.Signing.PrivateKey) {
        self.key = key
    }

    /// Loads the key, or creates it in the Secure Enclave on first use.
    static func load() throws -> SecureEnclaveKey {
        let directory = try FileManager.default
            .url(for: .applicationSupportDirectory, in: .userDomainMask, appropriateFor: nil, create: true)
            .appending(path: "DesktopArc", directoryHint: .isDirectory)
        let url = directory.appending(path: "device-key.secure-enclave")
        let path = url.path(percentEncoded: false)
        if FileManager.default.fileExists(atPath: path) {
            let data = try Data(contentsOf: url)
            return SecureEnclaveKey(key: try SecureEnclave.P256.Signing.PrivateKey(dataRepresentation: data))
        }
        let key = try SecureEnclave.P256.Signing.PrivateKey()
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        guard FileManager.default.createFile(atPath: path, contents: key.dataRepresentation, attributes: [.posixPermissions: 0o600]) else {
            throw CocoaError(.fileWriteUnknown, userInfo: [NSFilePathErrorKey: path])
        }
        return SecureEnclaveKey(key: key)
    }

    func publicKey() -> Data {
        key.publicKey.x963Representation
    }

    func sign(message: Data) throws -> Data {
        try key.signature(for: message).rawRepresentation
    }
}
