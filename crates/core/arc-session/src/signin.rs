// SPDX-License-Identifier: MPL-2.0

//! Sign-in on the host, design document 06.

use std::collections::{HashMap, VecDeque};
use std::net::IpAddr;
use std::time::{Duration, Instant};

use arc_identity::Fingerprint;
use arc_proto::v1::{Role, SignInFailure};

/// An account the host's operating system verified.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct VerifiedAccount {
    pub name: String,
    pub role: Role,
}

#[derive(Debug, thiserror::Error)]
pub enum AuthError {
    #[error("the user name or password is wrong")]
    Rejected,
    #[error("the password has expired or has to be changed at the host first")]
    PasswordChangeRequired,
    #[error("accounts without a password cannot sign in remotely")]
    EmptyPassword,
    #[error("sign-in failed: {0}")]
    System(String),
}

impl AuthError {
    pub fn failure(&self) -> SignInFailure {
        match self {
            AuthError::Rejected => SignInFailure::WrongCredentials,
            AuthError::PasswordChangeRequired => SignInFailure::PasswordChangeRequired,
            AuthError::EmptyPassword => SignInFailure::EmptyPassword,
            AuthError::System(_) => SignInFailure::HostError,
        }
    }
}

/// Checks host account credentials, with `LogonUser` on Windows hosts and
/// Open Directory on Mac hosts.
pub trait Authenticator: Send + Sync {
    fn verify(&self, user_name: &str, password: &str) -> Result<VerifiedAccount, AuthError>;
}

/// Failures that lock a method, the window they count in, and the lock time.
pub const MAX_FAILURES: usize = 5;
pub const FAILURE_WINDOW: Duration = Duration::from_secs(15 * 60);
pub const LOCK_TIME: Duration = Duration::from_secs(5 * 60);

#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
enum LimitKey {
    Device(Fingerprint),
    Address(IpAddr),
}

#[derive(Debug, Default)]
struct Record {
    failures: VecDeque<Instant>,
    locked_until: Option<Instant>,
}

/// Rate limiting per client key and per source address. Five failures within
/// 15 minutes lock sign-in for 5 minutes. Brokered sessions count by key
/// only, because their signaling arrives from the broker's address.
#[derive(Debug, Default)]
pub struct RateLimiter {
    records: HashMap<LimitKey, Record>,
}

impl RateLimiter {
    /// Returns the remaining lock time when the client key or the address is locked.
    pub fn locked(&self, device: Fingerprint, address: Option<IpAddr>, now: Instant) -> Option<Duration> {
        limit_keys(device, address)
            .filter_map(|key| self.records.get(&key)?.locked_until)
            .filter(|until| *until > now)
            .map(|until| until - now)
            .max()
    }

    pub fn failure(&mut self, device: Fingerprint, address: Option<IpAddr>, now: Instant) {
        for key in limit_keys(device, address) {
            let record = self.records.entry(key).or_default();
            while record.failures.front().is_some_and(|time| now.duration_since(*time) > FAILURE_WINDOW) {
                record.failures.pop_front();
            }
            record.failures.push_back(now);
            if record.failures.len() >= MAX_FAILURES {
                record.failures.clear();
                record.locked_until = Some(now + LOCK_TIME);
            }
        }
    }

    /// A successful sign-in clears the client key's record. The address keeps
    /// its record, because other devices may share it.
    pub fn success(&mut self, device: Fingerprint) {
        self.records.remove(&LimitKey::Device(device));
    }

    /// Drops records without recent failures or an active lock.
    pub fn purge(&mut self, now: Instant) {
        self.records.retain(|_, record| {
            let recent = record.failures.back().is_some_and(|time| now.duration_since(*time) <= FAILURE_WINDOW);
            let locked = record.locked_until.is_some_and(|until| until > now);
            recent || locked
        });
    }
}

fn limit_keys(device: Fingerprint, address: Option<IpAddr>) -> impl Iterator<Item = LimitKey> {
    std::iter::once(LimitKey::Device(device)).chain(address.map(LimitKey::Address))
}
