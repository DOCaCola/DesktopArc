// SPDX-License-Identifier: MPL-2.0

import SwiftUI

@MainActor
@Observable
final class SignInModel {
    var userName: String
    var password = ""
    var pairDevice = false
    var savePassword: Bool
    var message: String?
    var isSigningIn = false
    /// The host offers sign-in with one of its accounts.
    let offersAccount: Bool
    /// The host offers to ask the person signed in there, design document 06.
    let offersAsking: Bool
    /// An attended request asks only to watch the host.
    var asksViewOnly = false
    /// The latest attempt asked the person at the host, so no account or password applies.
    var isAsking = false
    /// The host shows the request, and the person at the host decides.
    var isAwaitingAnswer = false

    init(userName: String, savePassword: Bool, offersAccount: Bool, offersAsking: Bool) {
        self.userName = userName
        self.savePassword = savePassword
        self.offersAccount = offersAccount
        self.offersAsking = offersAsking
    }
}

struct SignInView: View {
    @Bindable var model: SignInModel
    let computerName: String
    /// Computers from Quick Connect have no keychain item until the user saves them.
    let canSavePassword: Bool
    let onSignIn: () -> Void
    let onAsk: () -> Void
    let onCancel: () -> Void

    var body: some View {
        VStack(alignment: .leading, spacing: 12) {
            Text("Sign in to \(computerName)")
                .font(.headline)
            if model.offersAccount {
                Text("Use an account on this computer. A domain account can be entered as DOMAIN\\user or user@domain.")
                    .foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
                Form {
                    TextField("User name", text: $model.userName)
                    SecureField("Password", text: $model.password)
                    if canSavePassword {
                        Toggle("Save password in the keychain", isOn: $model.savePassword)
                    }
                    Toggle("Remember this Mac", isOn: $model.pairDevice)
                }
                .disabled(model.isSigningIn)
            }
            if model.offersAsking {
                if model.offersAccount {
                    Divider()
                }
                Text("Without an account, ask the person using \(computerName) to allow this session.")
                    .foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
                HStack {
                    Button("Ask to Share Screen", action: onAsk)
                        .disabled(model.isSigningIn)
                    Toggle("View only", isOn: $model.asksViewOnly)
                        .disabled(model.isSigningIn)
                }
            }
            if model.isAwaitingAnswer {
                Text("Waiting for the person at \(computerName) to answer…")
                    .fixedSize(horizontal: false, vertical: true)
            }
            if let message = model.message {
                Text(message)
                    .foregroundStyle(.red)
                    .fixedSize(horizontal: false, vertical: true)
            }
            HStack {
                if model.isSigningIn {
                    ProgressView()
                        .controlSize(.small)
                }
                Spacer()
                Button("Cancel", role: .cancel, action: onCancel)
                    .keyboardShortcut(.cancelAction)
                if model.offersAccount {
                    Button("Sign In", action: onSignIn)
                        .keyboardShortcut(.defaultAction)
                        .disabled(model.userName.isEmpty || model.isSigningIn)
                }
            }
        }
        .padding(20)
        .frame(width: 380)
    }
}
