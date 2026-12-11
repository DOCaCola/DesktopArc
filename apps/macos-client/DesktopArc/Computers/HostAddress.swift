// SPDX-License-Identifier: MPL-2.0

import Foundation

/// A host name or IP address with a port, as the user types it, for example
/// `192.168.1.20`, `studio-pc.local:40410`, `2001:db8::20`, or `[2001:db8::20]:40400`.
struct HostAddress: Equatable {
    /// TCP port of a host's direct-mode listener.
    static let defaultPort: UInt16 = 40400
    /// Links such as desktoparc://studio-pc.local:40410 connect to the address they name.
    static let urlScheme = "desktoparc"

    let host: String
    let port: UInt16

    init(host: String, port: UInt16) {
        self.host = host
        self.port = port
    }

    /// IPv6 addresses need brackets to carry a port, because they contain colons themselves.
    init?(parsing text: String) {
        let text = text.trimmingCharacters(in: .whitespacesAndNewlines)
        let host: Substring
        let portText: Substring?
        if text.hasPrefix("[") {
            guard let end = text.firstIndex(of: "]") else { return nil }
            host = text[text.index(after: text.startIndex)..<end]
            let rest = text[text.index(after: end)...]
            guard rest.isEmpty || rest.hasPrefix(":") else { return nil }
            portText = rest.isEmpty ? nil : rest.dropFirst()
        } else if text.filter({ $0 == ":" }).count == 1 {
            let colon = text.firstIndex(of: ":")!
            host = text[..<colon]
            portText = text[text.index(after: colon)...]
        } else {
            host = Substring(text)
            portText = nil
        }
        guard !host.isEmpty, !host.contains(where: \.isWhitespace) else { return nil }
        if let portText {
            guard let port = UInt16(portText), port > 0 else { return nil }
            self.init(host: String(host), port: port)
        } else {
            self.init(host: String(host), port: Self.defaultPort)
        }
    }

    /// The address of a desktoparc link, for example desktoparc://[2001:db8::20]:40410.
    init?(url: URL) {
        guard url.scheme == Self.urlScheme, let host = url.host(), !host.isEmpty else { return nil }
        if let port = url.port {
            guard let port = UInt16(exactly: port), port > 0 else { return nil }
            self.init(host: host, port: port)
        } else {
            self.init(host: host, port: Self.defaultPort)
        }
    }

    /// The form the user types, with the port only when it differs from the default.
    var text: String {
        let bracketedHost = host.contains(":") ? "[\(host)]" : host
        return port == Self.defaultPort ? host : "\(bracketedHost):\(port)"
    }
}
