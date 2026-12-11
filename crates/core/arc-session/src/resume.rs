// SPDX-License-Identifier: MPL-2.0

//! Resume tokens, design document 05.
//!
//! A client whose peer connection dropped reconnects with its token and skips
//! the sign-in, for 60 seconds after the drop.

use std::collections::HashMap;
use std::time::{Duration, Instant};

use arc_identity::Fingerprint;
use arc_proto::v1::Role;
use data_encoding::BASE64URL_NOPAD;
use rand::RngCore;

pub const RESUME_WINDOW: Duration = Duration::from_secs(60);

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ResumeGrant {
    pub device: Fingerprint,
    pub account: String,
    pub role: Role,
    /// The first sign-in of the session, so the host's time limit counts across resumes.
    pub signed_in_at: Instant,
}

#[derive(Debug)]
struct Entry {
    grant: ResumeGrant,
    /// Unset while the session that received the token runs.
    valid_until: Option<Instant>,
}

#[derive(Debug, Default)]
pub struct ResumeTokens {
    entries: HashMap<String, Entry>,
}

impl ResumeTokens {
    pub fn issue(&mut self, grant: ResumeGrant) -> String {
        let mut bytes = [0u8; 32];
        rand::rngs::OsRng.fill_bytes(&mut bytes);
        let token = BASE64URL_NOPAD.encode(&bytes);
        self.entries.insert(token.clone(), Entry { grant, valid_until: None });
        token
    }

    /// Starts the resume window when the token's session ends.
    pub fn session_ended(&mut self, token: &str, now: Instant) {
        if let Some(entry) = self.entries.get_mut(token) {
            entry.valid_until = Some(now + RESUME_WINDOW);
        }
    }

    /// Redeems a token once. The token only works for the device it was issued to.
    pub fn redeem(&mut self, token: &str, device: Fingerprint, now: Instant) -> Option<ResumeGrant> {
        let entry = self.entries.remove(token)?;
        let valid = entry.grant.device == device && entry.valid_until.is_none_or(|until| now <= until);
        valid.then_some(entry.grant)
    }

    /// Whether a token from an ended session is still inside its window.
    pub fn pending(&self, now: Instant) -> bool {
        self.entries.values().any(|entry| entry.valid_until.is_some_and(|until| now <= until))
    }

    /// Drops every token of a device, for a device whose access ends.
    pub fn revoke_device(&mut self, device: Fingerprint) {
        self.entries.retain(|_, entry| entry.grant.device != device);
    }

    pub fn purge(&mut self, now: Instant) {
        self.entries.retain(|_, entry| entry.valid_until.is_none_or(|until| now <= until));
    }
}
