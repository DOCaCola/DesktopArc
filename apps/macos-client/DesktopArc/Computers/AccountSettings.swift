// SPDX-License-Identifier: MPL-2.0

import CoreImage.CIFilterBuiltins
import SwiftUI

/// Settings > Account, where this Mac signs in to a broker account.
struct AccountSettings: View {
    let account: AccountModel
    @AppStorage(AppSettings.brokerURL) private var brokerURL = ""

    var body: some View {
        Form {
            Section {
                TextField("Broker", text: $brokerURL, prompt: Text(verbatim: "https://broker.example.com"))
                    .disabled(account.status != .signedOut)
                Text(verbatim: "The DesktopArc broker of your account. A broker with a self-signed certificate needs the certificate's fingerprint after its address, as in https://broker.example.com/#sha256=…")
                    .font(.callout)
                    .foregroundStyle(.secondary)
            }
            Section {
                status
                if let problem = account.problem {
                    Label(problem, systemImage: "exclamationmark.triangle")
                        .foregroundStyle(.secondary)
                }
            }
        }
    }

    @ViewBuilder
    private var status: some View {
        switch account.status {
        case .signedOut:
            Text("Sign in to reach the computers of your account from other networks.")
            Button("Sign In…") { account.signIn() }
                .disabled(brokerURL.trimmingCharacters(in: .whitespaces).isEmpty)
        case .enrolling(nil):
            ProgressView("Asking the broker for a code…")
            Button("Cancel") { account.cancelSignIn() }
        case .enrolling(let code?):
            EnrollmentCodeView(code: code) { account.cancelSignIn() }
        case .connecting:
            ProgressView("Connecting to the broker…")
            Button("Sign Out") { account.signOut() }
        case .connected(let info):
            LabeledContent("Name", value: info.displayName)
            LabeledContent("Email", value: info.email)
            LabeledContent("Computers", value: "\(account.hosts.filter(\.online).count) of \(account.hosts.count) online")
            Button("Sign Out") { account.signOut() }
        case .signingOut:
            ProgressView("Signing out…")
        }
    }
}

/// The code the user enters on the broker's website, with a QR code of the
/// page that already contains it.
private struct EnrollmentCodeView: View {
    let code: EnrollmentCode
    let onCancel: () -> Void

    var body: some View {
        VStack(spacing: 12) {
            Text("Open \(code.verificationUri) on any device, sign in to your account, and enter this code:")
                .multilineTextAlignment(.center)
            Text(verbatim: code.userCode)
                .font(.system(.largeTitle, design: .monospaced))
                .textSelection(.enabled)
            if let qrCode = Self.qrCode(code.verificationUriComplete) {
                Image(nsImage: qrCode)
                    .interpolation(.none)
                    .resizable()
                    .frame(width: 160, height: 160)
                    .accessibilityLabel("QR code of the page with the code")
            }
            Text("The code expires in \(code.expiresIn / 60) minutes.")
                .font(.callout)
                .foregroundStyle(.secondary)
            HStack {
                Button("Open in Browser") {
                    NSWorkspace.shared.open(URL(string: code.verificationUriComplete)!)
                }
                Button("Cancel", action: onCancel)
            }
        }
        .frame(maxWidth: .infinity)
    }

    private static func qrCode(_ text: String) -> NSImage? {
        let filter = CIFilter.qrCodeGenerator()
        filter.message = Data(text.utf8)
        filter.correctionLevel = "M"
        guard let output = filter.outputImage else { return nil }
        let representation = NSCIImageRep(ciImage: output)
        let image = NSImage(size: representation.size)
        image.addRepresentation(representation)
        return image
    }
}

/// Settings > Network, how sessions through the account travel.
struct NetworkSettings: View {
    let account: AccountModel
    @AppStorage(AppSettings.accountConnectionMode) private var connectionMode = AccountConnectionMode.automatic
    @AppStorage(AppSettings.accountProxy) private var proxy = ""

    var body: some View {
        Form {
            Section("Sessions Through the Account") {
                Picker("Connection", selection: $connectionMode) {
                    ForEach(AccountConnectionMode.allCases, id: \.self) { mode in
                        Text(mode.title).tag(mode)
                    }
                }
                Text(explanation)
                    .font(.callout)
                    .foregroundStyle(.secondary)
            }
            Section("Proxy") {
                TextField("HTTP proxy", text: $proxy, prompt: Text(verbatim: AccountModel.systemProxy ?? "http://proxy.example.com:8080"))
                    .onSubmit { account.applyNetworkSettings() }
                Text(proxyExplanation)
                    .font(.callout)
                    .foregroundStyle(.secondary)
            }
        }
        .onChange(of: connectionMode) {
            account.applyNetworkSettings()
        }
        .onDisappear {
            account.applyNetworkSettings()
        }
    }

    private var explanation: String {
        switch connectionMode {
        case .automatic: "Sessions take a direct path between this Mac and the computer where the networks allow one, and the broker's relay otherwise."
        case .direct: "Sessions take only direct paths. They fail where a firewall or NAT allows no direct path."
        case .relay: "Sessions always go through the broker's relay, so the computer never learns this Mac's addresses. This adds latency."
        }
    }

    private var proxyExplanation: String {
        let system = AccountModel.systemProxy.map { "the HTTPS proxy of this Mac's network settings, now \($0)" }
            ?? "the HTTPS proxy of this Mac's network settings, which has none now"
        return "Carries the connection to the broker and relayed sessions over TCP. Without an entry, DesktopArc uses \(system). Applies when you press Return or close Settings."
    }
}
