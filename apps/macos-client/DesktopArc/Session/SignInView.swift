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
    /// The user chose to ask the person at the host while the host also offers its accounts.
    @State private var choosesAsking = false

    var body: some View {
        HStack(alignment: .top, spacing: 16) {
            Image(nsImage: NSApp.applicationIconImage)
                .resizable()
                .frame(width: 64, height: 64)
                .accessibilityHidden(true)
            VStack(alignment: .leading, spacing: 12) {
                Text("Sign in to “\(computerName)”")
                    .font(.headline)
                Text(explanation)
                    .fixedSize(horizontal: false, vertical: true)
                Form {
                    if model.offersAccount, model.offersAsking {
                        Picker("Connect:", selection: $choosesAsking) {
                            Text("As a user of this computer").tag(false)
                            Text("By asking for permission").tag(true)
                        }
                        .pickerStyle(.radioGroup)
                    }
                    if usesAccount {
                        TextField("Name:", text: $model.userName)
                        SecureField("Password:", text: $model.password)
                        if canSavePassword {
                            Toggle("Remember this password in my keychain", isOn: $model.savePassword)
                        }
                        Toggle("Remember this Mac", isOn: $model.pairDevice)
                    } else {
                        Toggle("Ask only to observe", isOn: $model.asksViewOnly)
                    }
                }
                .disabled(model.isSigningIn)
                if model.isAwaitingAnswer {
                    Text("Waiting for the person at \(computerName) to answer…")
                        .foregroundStyle(.secondary)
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
                    if usesAccount {
                        Button("Sign In", action: onSignIn)
                            .keyboardShortcut(.defaultAction)
                            .disabled(model.userName.isEmpty || model.isSigningIn)
                    } else {
                        Button("Ask", action: onAsk)
                            .keyboardShortcut(.defaultAction)
                            .disabled(model.isSigningIn)
                    }
                }
            }
        }
        .padding(20)
        .frame(width: 460)
    }

    /// Whether the sheet signs in with an account of the host, or asks the person at the host.
    private var usesAccount: Bool {
        model.offersAccount && !choosesAsking
    }

    private var explanation: String {
        if usesAccount {
            "Enter the name and password of an account on this computer. Enter a domain account as DOMAIN\\user or user@domain."
        } else {
            "The person using \(computerName) decides whether to allow this session."
        }
    }
}
