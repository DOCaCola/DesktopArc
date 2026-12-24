// SPDX-License-Identifier: MPL-2.0
import CFNetwork
import SwiftUI

/// Run the app's account model with a private settings domain, a disposable
/// device key and an isolated broker. Never read or edit the user's defaults.
@MainActor
final class AccountFixture {
    private let suite: String
    private let defaults: UserDefaults
    private let model: AccountModel

    private init(url: String, proxy: String, key: String, signedIn: Bool) {
        let domain = "org.desktoparc.tests." + UUID().uuidString
        let preferences = UserDefaults(suiteName: domain)!
        suite = domain
        defaults = preferences
        preferences.set(url, forKey: AppSettings.brokerURL)
        preferences.set(signedIn, forKey: AppSettings.isSignedInToAccount)
        preferences.set(signedIn ? "" : proxy, forKey: AppSettings.accountProxy)
        preferences.set("automatic", forKey: AppSettings.accountConnectionMode)
        model = AccountModel(defaults: preferences, keyPath: { key }, resolveProxy: { target in
            precondition(target.absoluteString == url)
            // An explicit choice must take priority over the system result.
            return signedIn ? proxy : "http://127.0.0.1:1"
        })
    }

    private func wait(_ ready: () -> Bool) async throws {
        let until = ContinuousClock.now.advanced(by: .seconds(10))
        while !ready() {
            if let error = model.problem { fatalError(error) }
            precondition(ContinuousClock.now < until, "Account model did not reach expected state")
            try await Task.sleep(for: .milliseconds(10))
        }
    }

    private func layout() {
        _ = NSApplication.shared
        let view = NSHostingView(rootView: AccountSettings(account: model).defaultAppStorage(defaults))
        let size = view.fittingSize
        precondition(size.width > 0 && size.height > 0)
    }

    private func challenge() async throws -> EnrollmentCode {
        model.signIn()
        try await wait {
            if case .enrolling(.some) = model.status { return true }
            return false
        }
        guard case let .enrolling(code?) = model.status else { fatalError("Missing approval code") }
        return code
    }

    static func enroll(url: String, proxy: String, key: String) async throws {
        let test = AccountFixture(url: url, proxy: proxy, key: key, signedIn: false)
        defer { test.defaults.removePersistentDomain(forName: test.suite) }
        let first = try await test.challenge()
        test.model.cancelSignIn()
        precondition(test.model.status == .signedOut)
        let code = try await test.challenge()
        precondition(first.userCode != code.userCode && code.expiresIn == 600)
        precondition(code.verificationUriComplete == code.verificationUri + "?code=" + code.userCode)
        test.layout()
        let prompt = "Open \(code.verificationUri) and enter \(code.userCode) (valid for \(code.expiresIn) seconds)\n"
        FileHandle.standardOutput.write(Data(prompt.utf8))
        try await test.wait {
            switch test.model.status {
            case .signedOut, .connected: true
            default: false
            }
        }
        let enrolled = test.defaults.bool(forKey: AppSettings.isSignedInToAccount)
        switch test.model.status {
        case let .connected(info):
            precondition(enrolled && !info.deviceId.isEmpty && info.email == "demo@example.test" && info.displayName == "Demo")
            print("Swift enrollment approved")
        case .signedOut:
            precondition(!enrolled && test.model.problem == "access_denied")
            print("Swift enrollment declined")
        default: fatalError("Unexpected enrollment response")
        }
    }

    static func signOut(url: String, device: String, proxy: String, pin: String, key: String) async throws {
        let test = AccountFixture(url: url, proxy: proxy, key: key, signedIn: true)
        defer { test.defaults.removePersistentDomain(forName: test.suite) }
        let model = test.model
        model.start()
        try await test.wait { !model.hosts.isEmpty }
        guard case let .connected(info) = model.status, let host = model.hosts.first else {
            fatalError("Missing account after restart")
        }
        precondition(info.email == "demo@example.test" && model.systemProxy == proxy)
        precondition(host.deviceId == device && host.fingerprint == pin && !host.online && host.lastSeen != nil)
        test.layout()
        model.signOut()
        try await test.wait { model.status == .signedOut }
        precondition(model.problem == nil && model.hosts.isEmpty && model.account == nil)
        precondition(!test.defaults.bool(forKey: AppSettings.isSignedInToAccount))
        print("Swift account removal confirmed")
    }

    static func checkProxySelection() async {
        let url = URL(string: "https://broker.example.test/")!
        let fixed: [String: Any] = [
            kCFNetworkProxiesHTTPSEnable as String: 1,
            kCFNetworkProxiesHTTPSProxy as String: "fixed.example.test",
            kCFNetworkProxiesHTTPSPort as String: 3128
        ]
        let selected = await SystemProxy.resolve(for: url, settings: fixed as CFDictionary)
        precondition(selected == "http://fixed.example.test:3128")
        let automatic: [String: Any] = [
            kCFNetworkProxiesProxyAutoConfigEnable as String: 1,
            kCFNetworkProxiesProxyAutoConfigJavaScript as String: """
                function FindProxyForURL(url, host) {
                    if (host == "broker.example.test") return "PROXY auto.example.test:8080";
                    return "DIRECT";
                }
                """
        ]
        let tunneled = await SystemProxy.resolve(for: url, settings: automatic as CFDictionary)
        let direct = await SystemProxy.resolve(for: URL(string: "https://elsewhere.example.test/")!,
                                               settings: automatic as CFDictionary)
        precondition(tunneled == "http://auto.example.test:8080" && direct == nil)
        print("Fixed settings and automatic proxy selection passed")
    }
}
