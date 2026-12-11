// SPDX-License-Identifier: MPL-2.0

import Foundation
import Security

struct KeychainError: LocalizedError {
    let status: OSStatus

    var errorDescription: String? {
        SecCopyErrorMessageString(status, nil) as String? ?? "Keychain error \(status)"
    }
}

/// Passwords of host accounts, kept in the user's keychain with one item per saved computer.
enum PasswordStore {
    private static let service = "org.desktoparc.client.host-account"

    private static func query(for computerID: UUID) -> [CFString: Any] {
        [
            kSecClass: kSecClassGenericPassword,
            kSecAttrService: service,
            kSecAttrAccount: computerID.uuidString,
        ]
    }

    /// Tells whether a password is saved, without reading it, which needs no keychain prompt.
    static func containsPassword(for computerID: UUID) throws -> Bool {
        let status = SecItemCopyMatching(query(for: computerID) as CFDictionary, nil)
        switch status {
        case errSecSuccess: return true
        case errSecItemNotFound: return false
        default: throw KeychainError(status: status)
        }
    }

    static func password(for computerID: UUID) throws -> String? {
        var search = query(for: computerID)
        search[kSecReturnData] = true
        var result: CFTypeRef?
        let status = SecItemCopyMatching(search as CFDictionary, &result)
        switch status {
        case errSecSuccess: return String(decoding: result as! Data, as: UTF8.self)
        case errSecItemNotFound: return nil
        default: throw KeychainError(status: status)
        }
    }

    /// Saves the password, replacing an earlier one. The label names the
    /// computer, so the item is recognizable in Keychain Access.
    static func save(_ password: String, for computer: Computer) throws {
        let data = Data(password.utf8)
        let label = "DesktopArc: \(computer.name)"
        let update: [CFString: Any] = [kSecValueData: data, kSecAttrLabel: label]
        var status = SecItemUpdate(query(for: computer.id) as CFDictionary, update as CFDictionary)
        if status == errSecItemNotFound {
            let item = query(for: computer.id).merging(update) { $1 }
            status = SecItemAdd(item as CFDictionary, nil)
        }
        guard status == errSecSuccess else { throw KeychainError(status: status) }
    }

    static func deletePassword(for computerID: UUID) throws {
        let status = SecItemDelete(query(for: computerID) as CFDictionary)
        guard status == errSecSuccess || status == errSecItemNotFound else { throw KeychainError(status: status) }
    }
}
