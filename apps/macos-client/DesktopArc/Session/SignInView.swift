// SPDX-License-Identifier: MPL-2.0

import SwiftUI

@MainActor
@Observable
final class SignInModel {
    var userName: String
    var password = ""
    var pairDevice = false
    var message: String?
    var isSigningIn = false

    init(userName: String) {
        self.userName = userName
    }
}

struct SignInView: View {
    @Bindable var model: SignInModel
    let computerName: String
    let onSignIn: () -> Void
    let onCancel: () -> Void

    var body: some View {
        VStack(alignment: .leading, spacing: 12) {
            Text("Sign in to \(computerName)")
                .font(.headline)
            Text("Use an account on this computer. A domain account can be entered as DOMAIN\\user or user@domain.")
                .foregroundStyle(.secondary)
                .fixedSize(horizontal: false, vertical: true)
            Form {
                TextField("User name", text: $model.userName)
                SecureField("Password", text: $model.password)
                Toggle("Remember this Mac", isOn: $model.pairDevice)
            }
            .disabled(model.isSigningIn)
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
                Button("Sign In", action: onSignIn)
                    .keyboardShortcut(.defaultAction)
                    .disabled(model.userName.isEmpty || model.isSigningIn)
            }
        }
        .padding(20)
        .frame(width: 380)
    }
}
