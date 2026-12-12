// SPDX-License-Identifier: MPL-2.0

import CoreImage.CIFilterBuiltins
import SwiftUI

/// Settings > Account, where this Mac signs in to a broker account and
/// chooses how sessions through the account travel.
struct AccountSettings: View {
    let account: AccountModel
    @AppStorage(AppSettings.brokerURL) private var brokerURL = ""
    @AppStorage(AppSettings.accountConnectionMode) private var connectionMode = AccountConnectionMode.automatic
    @AppStorage(AppSettings.accountProxy) private var proxy = ""

    var body: some View {
        Form {
            Section {
                status
                if let problem = account.problem {
                    Label(problem, systemImage: "exclamationmark.triangle.fill")
                        .foregroundStyle(.secondary)
                }
            }
            Section {
                TextField("Server", text: $brokerURL, prompt: Text(verbatim: "https://broker.example.com"))
                    .disabled(account.status != .signedOut)
            } footer: {
                Text(verbatim: "A server with a self-signed certificate needs the certificate's fingerprint after its address, as in https://broker.example.com/#sha256=…")
                    .formFooter()
            }
            Section {
                Picker("Connection", selection: $connectionMode) {
                    ForEach(AccountConnectionMode.allCases, id: \.self) { mode in
                        Text(mode.title).tag(mode)
                    }
                }
                TextField("HTTP proxy", text: $proxy, prompt: Text(verbatim: account.systemProxy ?? "None"))
                    .onSubmit { account.applyNetworkSettings() }
            } header: {
                Text("Network")
            } footer: {
                Text(networkExplanation)
                    .formFooter()
            }
        }
        .settingsPane()
        .onChange(of: connectionMode) {
            account.applyNetworkSettings()
        }
        .onDisappear {
            account.applyNetworkSettings()
        }
    }

    @ViewBuilder
    private var status: some View {
        switch account.status {
        case .signedOut:
            AccountHeader(title: "Not Signed In", detail: "Sign in to reach your computers from any network.") {
                Button("Sign In…") { account.signIn() }
                    .disabled(brokerURL.trimmingCharacters(in: .whitespaces).isEmpty)
            }
        case .enrolling(nil):
            AccountHeader(title: "Signing In", detail: "Asking the server for a code…") {
                Button("Cancel") { account.cancelSignIn() }
            }
        case .enrolling(let code?):
            EnrollmentCodeView(code: code) { account.cancelSignIn() }
        case .connecting:
            AccountHeader(title: "Connecting", detail: "Connecting to the server…") {
                Button("Sign Out") { account.signOut() }
            }
        case .connected(let info):
            AccountHeader(title: info.displayName, detail: info.email) {
                Button("Sign Out") { account.signOut() }
            }
            LabeledContent("Computers", value: "\(account.hosts.filter(\.online).count) of \(account.hosts.count) online")
        case .signingOut:
            AccountHeader(title: "Signing Out", detail: "") {
                ProgressView()
                    .controlSize(.small)
            }
        }
    }

    private var networkExplanation: String {
        let connection = switch connectionMode {
        case .automatic: "Sessions connect directly where the networks allow it, and through the server's relay otherwise."
        case .direct: "Sessions connect only directly, and fail where a firewall allows no direct path."
        case .relay: "Sessions always go through the server's relay, which hides this Mac's addresses and adds latency."
        }
        return "\(connection) Without a proxy, DesktopArc uses the proxy from this Mac's network settings."
    }
}

/// The account's picture, name, and detail, with a button at the end.
private struct AccountHeader<Action: View>: View {
    let title: String
    let detail: String
    @ViewBuilder let action: Action

    var body: some View {
        HStack(spacing: 12) {
            Image(systemName: "person.crop.circle.fill")
                .font(.system(size: 40))
                .symbolRenderingMode(.hierarchical)
                .foregroundStyle(.secondary)
                .accessibilityHidden(true)
            VStack(alignment: .leading, spacing: 2) {
                Text(title)
                    .font(.headline)
                if !detail.isEmpty {
                    Text(detail)
                        .foregroundStyle(.secondary)
                }
            }
            Spacer()
            action
        }
        .padding(.vertical, 4)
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
