// SPDX-License-Identifier: MPL-2.0

//! Sign-in at the host's sign-in and lock screens, design document 06.
//!
//! The client that owns input sends an account and its password, and the
//! credential provider in LogonUI signs it in or unlocks it. One request
//! runs at a time. The audit log records each request with the account
//! name and the result.

use arc_proto::v1::control_message::Body;
use arc_proto::v1::{ConsoleSignIn, ConsoleSignInResult};
use serde_json::json;
use windows::Win32::System::RemoteDesktop::WTSGetActiveConsoleSessionId;

use super::{ClientId, HostLoop};
use crate::console::{Outcome, Request};

impl HostLoop {
    pub(super) fn console_sign_in(&mut self, id: ClientId, request: ConsoleSignIn) {
        if self.console_request.is_some() {
            self.send_to(
                id,
                Body::ConsoleSignInResult(ConsoleSignInResult {
                    signed_in: false,
                    message: "another sign-in at the remote computer's sign-in screen is under way".into(),
                }),
            );
            return;
        }
        let Some(client) = self.session.as_ref().and_then(|session| session.client(id)) else {
            return;
        };
        tracing::info!(client = id, user = request.user_name, "sign-in at the console requested");
        self.audit.record(
            "console_sign_in",
            json!({ "device": client.fingerprint_hex(), "device_name": client.client_name, "user": request.user_name }),
        );
        self.console_request = Some(request.user_name.clone());
        self.console.request(Request {
            client: id,
            session: unsafe { WTSGetActiveConsoleSessionId() },
            user_name: request.user_name,
            password: request.password,
        });
    }

    /// The credential provider answered, or the request found no sign-in screen.
    pub(super) fn console_outcome(&mut self, outcome: Outcome) {
        let user = self.console_request.take();
        tracing::info!(
            client = outcome.client,
            user,
            signed_in = outcome.signed_in,
            details = outcome.message,
            "sign-in at the console ended"
        );
        self.audit.record(
            "console_sign_in_result",
            json!({ "user": user, "signed_in": outcome.signed_in, "reason": outcome.message }),
        );
        self.send_to(
            outcome.client,
            Body::ConsoleSignInResult(ConsoleSignInResult { signed_in: outcome.signed_in, message: outcome.message }),
        );
    }
}
