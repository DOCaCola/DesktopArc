// SPDX-License-Identifier: MPL-2.0

//! Accounts, devices, and pending enrollments in SQLite.

use std::path::Path;
use std::sync::Mutex;

use arc_broker_proto::enroll::{DeviceDescription, ErrorCode};
use arc_broker_proto::{Account, DeviceRole};
use argon2::Argon2;
use argon2::password_hash::{PasswordHash, PasswordHasher, PasswordVerifier, SaltString};
use rusqlite::{Connection, OptionalExtension, Row, params};
use sha2::{Digest, Sha256};

const SCHEMA: &str = "
PRAGMA foreign_keys = ON;
PRAGMA journal_mode = WAL;
CREATE TABLE IF NOT EXISTS accounts (
    id INTEGER PRIMARY KEY,
    email TEXT NOT NULL UNIQUE COLLATE NOCASE,
    display_name TEXT NOT NULL,
    password_hash TEXT NOT NULL,
    created INTEGER NOT NULL
);
CREATE TABLE IF NOT EXISTS devices (
    device_id TEXT PRIMARY KEY,
    account_id INTEGER NOT NULL REFERENCES accounts(id) ON DELETE CASCADE,
    key TEXT NOT NULL UNIQUE,
    role TEXT NOT NULL,
    name TEXT NOT NULL,
    platform TEXT NOT NULL,
    enrolled INTEGER NOT NULL,
    last_seen INTEGER
);
CREATE TABLE IF NOT EXISTS device_codes (
    device_code TEXT PRIMARY KEY,
    user_code TEXT NOT NULL UNIQUE,
    key TEXT NOT NULL,
    role TEXT NOT NULL,
    name TEXT NOT NULL,
    platform TEXT NOT NULL,
    expires INTEGER NOT NULL,
    interval INTEGER NOT NULL,
    last_poll INTEGER,
    state TEXT NOT NULL,
    account_id INTEGER REFERENCES accounts(id) ON DELETE CASCADE
);
CREATE TABLE IF NOT EXISTS enrollment_tokens (
    token_hash BLOB PRIMARY KEY,
    account_id INTEGER NOT NULL REFERENCES accounts(id) ON DELETE CASCADE,
    expires INTEGER NOT NULL
);
CREATE TABLE IF NOT EXISTS web_sessions (
    token_hash BLOB PRIMARY KEY,
    account_id INTEGER NOT NULL REFERENCES accounts(id) ON DELETE CASCADE,
    expires INTEGER NOT NULL
);
-- Devices that another process, such as `arc-broker device remove`,
-- removed. The running broker takes them and closes their connections.
CREATE TABLE IF NOT EXISTS device_removals (
    device_id TEXT PRIMARY KEY,
    account_id INTEGER NOT NULL,
    key TEXT NOT NULL,
    role TEXT NOT NULL,
    name TEXT NOT NULL,
    platform TEXT NOT NULL,
    last_seen INTEGER
);
";

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct AccountRecord {
    pub id: i64,
    pub email: String,
    pub display_name: String,
}

impl AccountRecord {
    pub fn to_proto(&self) -> Account {
        Account { email: self.email.clone(), display_name: self.display_name.clone() }
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct DeviceRecord {
    pub device_id: String,
    pub account_id: i64,
    /// Uncompressed SEC1 point in standard base64.
    pub key: String,
    pub role: DeviceRole,
    pub name: String,
    pub platform: String,
    pub last_seen: Option<u64>,
}

/// A device code from `/v1/device/authorize` that waits for the user.
#[derive(Clone, Debug)]
pub struct DeviceCode {
    pub device: DeviceDescription,
    pub expires: u64,
    pub interval: u32,
    pub last_poll: Option<u64>,
    pub state: CodeState,
    pub account_id: Option<i64>,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum CodeState {
    Pending,
    Approved,
    Declined,
}

pub struct Store {
    connection: Mutex<Connection>,
}

/// SHA-256 of a bearer secret, the form the store keeps.
pub fn secret_hash(secret: &str) -> Vec<u8> {
    Sha256::digest(secret.as_bytes()).to_vec()
}

fn role_text(role: DeviceRole) -> &'static str {
    match role {
        DeviceRole::Host => "host",
        DeviceRole::Client => "client",
    }
}

fn parse_role(text: &str) -> DeviceRole {
    match text {
        "host" => DeviceRole::Host,
        _ => DeviceRole::Client,
    }
}

fn state_text(state: CodeState) -> &'static str {
    match state {
        CodeState::Pending => "pending",
        CodeState::Approved => "approved",
        CodeState::Declined => "declined",
    }
}

fn parse_state(text: &str) -> CodeState {
    match text {
        "approved" => CodeState::Approved,
        "declined" => CodeState::Declined,
        _ => CodeState::Pending,
    }
}

const DEVICE_COLUMNS: &str = "device_id, account_id, key, role, name, platform, last_seen";

fn device_row(row: &Row) -> rusqlite::Result<DeviceRecord> {
    Ok(DeviceRecord {
        device_id: row.get(0)?,
        account_id: row.get(1)?,
        key: row.get(2)?,
        role: parse_role(&row.get::<_, String>(3)?),
        name: row.get(4)?,
        platform: row.get(5)?,
        last_seen: row.get(6)?,
    })
}

fn account_row(row: &Row) -> rusqlite::Result<AccountRecord> {
    Ok(AccountRecord { id: row.get(0)?, email: row.get(1)?, display_name: row.get(2)? })
}

fn device_by_key(connection: &Connection, key: &str) -> rusqlite::Result<Option<DeviceRecord>> {
    connection.query_row(&format!("SELECT {DEVICE_COLUMNS} FROM devices WHERE key = ?1"), [key], device_row).optional()
}

fn remove_device(connection: &Connection, device_id: &str) -> rusqlite::Result<Option<DeviceRecord>> {
    let record = connection
        .query_row(&format!("SELECT {DEVICE_COLUMNS} FROM devices WHERE device_id = ?1"), [device_id], device_row)
        .optional()?;
    connection.execute("DELETE FROM devices WHERE device_id = ?1", [device_id])?;
    Ok(record)
}

/// Adds a device to an account. A key that the account already has keeps its
/// record, so a device that lost its device ID gets it back. A key of another
/// account is refused, because the broker never moves a key.
fn enroll(
    connection: &Connection,
    account_id: i64,
    device: &DeviceDescription,
    now: u64,
) -> rusqlite::Result<Result<DeviceRecord, ErrorCode>> {
    if let Some(existing) = device_by_key(connection, &device.key)? {
        if existing.account_id != account_id {
            return Ok(Err(ErrorCode::KeyInUse));
        }
        connection.execute(
            "UPDATE devices SET name = ?2, platform = ?3 WHERE device_id = ?1",
            params![existing.device_id, device.name, device.platform],
        )?;
        return Ok(Ok(DeviceRecord { name: device.name.clone(), platform: device.platform.clone(), ..existing }));
    }
    let device_id = data_encoding::HEXLOWER.encode(&rand::random::<[u8; 16]>());
    connection.execute(
        "INSERT INTO devices (device_id, account_id, key, role, name, platform, enrolled) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7)",
        params![device_id, account_id, device.key, role_text(device.role), device.name, device.platform, now],
    )?;
    Ok(Ok(DeviceRecord {
        device_id,
        account_id,
        key: device.key.clone(),
        role: device.role,
        name: device.name.clone(),
        platform: device.platform.clone(),
        last_seen: None,
    }))
}

impl Store {
    pub fn open(path: &Path) -> rusqlite::Result<Store> {
        let connection = Connection::open(path)?;
        connection.execute_batch(SCHEMA)?;
        Ok(Store { connection: Mutex::new(connection) })
    }

    fn connection(&self) -> std::sync::MutexGuard<'_, Connection> {
        self.connection.lock().expect("a store operation panicked")
    }

    /// Creates an account. Returns `None` when the email address has one.
    pub fn add_account(
        &self,
        email: &str,
        display_name: &str,
        password: &str,
        now: u64,
    ) -> rusqlite::Result<Option<AccountRecord>> {
        let salt = SaltString::generate(&mut rand::rngs::OsRng);
        let hash = Argon2::default()
            .hash_password(password.as_bytes(), &salt)
            .expect("Argon2 with its default parameters hashes every password")
            .to_string();
        let connection = self.connection();
        let added = connection.execute(
            "INSERT INTO accounts (email, display_name, password_hash, created) VALUES (?1, ?2, ?3, ?4)
             ON CONFLICT (email) DO NOTHING",
            params![email, display_name, hash, now],
        )?;
        Ok((added == 1).then(|| AccountRecord {
            id: connection.last_insert_rowid(),
            email: email.to_string(),
            display_name: display_name.to_string(),
        }))
    }

    /// The account with this email address and password.
    pub fn check_password(&self, email: &str, password: &str) -> rusqlite::Result<Option<AccountRecord>> {
        let found = self
            .connection()
            .query_row("SELECT id, email, display_name, password_hash FROM accounts WHERE email = ?1", [email], |row| {
                Ok((account_row(row)?, row.get::<_, String>(3)?))
            })
            .optional()?;
        Ok(found.and_then(|(account, hash)| {
            let hash = PasswordHash::new(&hash).ok()?;
            Argon2::default().verify_password(password.as_bytes(), &hash).ok()?;
            Some(account)
        }))
    }

    pub fn account(&self, id: i64) -> rusqlite::Result<AccountRecord> {
        self.connection().query_row("SELECT id, email, display_name FROM accounts WHERE id = ?1", [id], account_row)
    }

    pub fn accounts(&self) -> rusqlite::Result<Vec<AccountRecord>> {
        let connection = self.connection();
        let mut statement = connection.prepare("SELECT id, email, display_name FROM accounts ORDER BY email")?;
        statement.query_map([], account_row)?.collect()
    }

    pub fn devices(&self, account_id: i64) -> rusqlite::Result<Vec<DeviceRecord>> {
        let connection = self.connection();
        let mut statement = connection
            .prepare(&format!("SELECT {DEVICE_COLUMNS} FROM devices WHERE account_id = ?1 ORDER BY role, name"))?;
        statement.query_map([account_id], device_row)?.collect()
    }

    pub fn device(&self, device_id: &str) -> rusqlite::Result<Option<DeviceRecord>> {
        self.connection()
            .query_row(&format!("SELECT {DEVICE_COLUMNS} FROM devices WHERE device_id = ?1"), [device_id], device_row)
            .optional()
    }

    pub fn device_by_key(&self, key: &str) -> rusqlite::Result<Option<DeviceRecord>> {
        device_by_key(&self.connection(), key)
    }

    /// Takes the name and platform a device reports when it connects.
    pub fn update_device(&self, device_id: &str, name: &str, platform: &str) -> rusqlite::Result<()> {
        self.connection().execute(
            "UPDATE devices SET name = ?2, platform = ?3 WHERE device_id = ?1",
            params![device_id, name, platform],
        )?;
        Ok(())
    }

    pub fn set_last_seen(&self, device_id: &str, time: u64) -> rusqlite::Result<()> {
        self.connection()
            .execute("UPDATE devices SET last_seen = ?2 WHERE device_id = ?1", params![device_id, time])?;
        Ok(())
    }

    pub fn remove_device(&self, device_id: &str) -> rusqlite::Result<Option<DeviceRecord>> {
        remove_device(&self.connection(), device_id)
    }

    /// Removes a device for a process other than the running broker and
    /// records the removal for the broker's [`Store::take_removals`].
    pub fn remove_device_announced(&self, device_id: &str) -> rusqlite::Result<Option<DeviceRecord>> {
        let mut connection = self.connection();
        let transaction = connection.transaction()?;
        transaction.execute(
            &format!(
                "INSERT OR REPLACE INTO device_removals ({DEVICE_COLUMNS}) SELECT {DEVICE_COLUMNS} FROM devices WHERE device_id = ?1"
            ),
            [device_id],
        )?;
        let record = remove_device(&transaction, device_id)?;
        transaction.commit()?;
        Ok(record)
    }

    /// Takes the removals that other processes recorded.
    pub fn take_removals(&self) -> rusqlite::Result<Vec<DeviceRecord>> {
        let mut connection = self.connection();
        let transaction = connection.transaction()?;
        let removals = transaction
            .prepare(&format!("SELECT {DEVICE_COLUMNS} FROM device_removals"))?
            .query_map([], device_row)?
            .collect::<rusqlite::Result<Vec<_>>>()?;
        transaction.execute("DELETE FROM device_removals", [])?;
        transaction.commit()?;
        Ok(removals)
    }

    pub fn add_device_code(
        &self,
        device_code: &str,
        user_code: &str,
        device: &DeviceDescription,
        expires: u64,
        interval: u32,
    ) -> rusqlite::Result<()> {
        self.connection().execute(
            "INSERT INTO device_codes (device_code, user_code, key, role, name, platform, expires, interval, state)
             VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, 'pending')",
            params![
                device_code,
                user_code,
                device.key,
                role_text(device.role),
                device.name,
                device.platform,
                expires,
                interval
            ],
        )?;
        Ok(())
    }

    fn code_where(&self, condition: &str, value: &str) -> rusqlite::Result<Option<DeviceCode>> {
        self.connection()
            .query_row(
                &format!(
                    "SELECT key, role, name, platform, expires, interval, last_poll, state, account_id
                     FROM device_codes WHERE {condition} = ?1"
                ),
                [value],
                |row| {
                    Ok(DeviceCode {
                        device: DeviceDescription {
                            key: row.get(0)?,
                            role: parse_role(&row.get::<_, String>(1)?),
                            name: row.get(2)?,
                            platform: row.get(3)?,
                        },
                        expires: row.get(4)?,
                        interval: row.get(5)?,
                        last_poll: row.get(6)?,
                        state: parse_state(&row.get::<_, String>(7)?),
                        account_id: row.get(8)?,
                    })
                },
            )
            .optional()
    }

    pub fn device_code(&self, device_code: &str) -> rusqlite::Result<Option<DeviceCode>> {
        self.code_where("device_code", device_code)
    }

    pub fn device_code_for_user_code(&self, user_code: &str) -> rusqlite::Result<Option<DeviceCode>> {
        self.code_where("user_code", user_code)
    }

    /// Records the user's answer for a pending code. Returns whether a pending
    /// code had the user code.
    pub fn decide(&self, user_code: &str, account_id: i64, approved: bool) -> rusqlite::Result<bool> {
        let state = if approved { CodeState::Approved } else { CodeState::Declined };
        let changed = self.connection().execute(
            "UPDATE device_codes SET state = ?2, account_id = ?3 WHERE user_code = ?1 AND state = 'pending'",
            params![user_code, state_text(state), account_id],
        )?;
        Ok(changed == 1)
    }

    pub fn record_poll(&self, device_code: &str, time: u64, interval: u32) -> rusqlite::Result<()> {
        self.connection().execute(
            "UPDATE device_codes SET last_poll = ?2, interval = ?3 WHERE device_code = ?1",
            params![device_code, time, interval],
        )?;
        Ok(())
    }

    pub fn remove_device_code(&self, device_code: &str) -> rusqlite::Result<()> {
        self.connection().execute("DELETE FROM device_codes WHERE device_code = ?1", [device_code])?;
        Ok(())
    }

    /// Enrolls the device of an approved code and removes the code.
    pub fn enroll_approved(
        &self,
        device_code: &str,
        account_id: i64,
        device: &DeviceDescription,
        now: u64,
    ) -> rusqlite::Result<Result<DeviceRecord, ErrorCode>> {
        let connection = self.connection();
        let enrolled = enroll(&connection, account_id, device, now)?;
        connection.execute("DELETE FROM device_codes WHERE device_code = ?1", [device_code])?;
        Ok(enrolled)
    }

    pub fn add_enrollment_token(&self, token: &str, account_id: i64, expires: u64) -> rusqlite::Result<()> {
        self.connection().execute(
            "INSERT INTO enrollment_tokens (token_hash, account_id, expires) VALUES (?1, ?2, ?3)",
            params![secret_hash(token), account_id, expires],
        )?;
        Ok(())
    }

    /// Enrolls a device with a token from the account's web page. The token
    /// serves one device, so a successful enrollment removes it.
    pub fn enroll_with_token(
        &self,
        token: &str,
        device: &DeviceDescription,
        now: u64,
    ) -> rusqlite::Result<Result<DeviceRecord, ErrorCode>> {
        let connection = self.connection();
        let hash = secret_hash(token);
        let found = connection
            .query_row("SELECT account_id, expires FROM enrollment_tokens WHERE token_hash = ?1", [&hash], |row| {
                Ok((row.get::<_, i64>(0)?, row.get::<_, u64>(1)?))
            })
            .optional()?;
        let Some((account_id, expires)) = found else { return Ok(Err(ErrorCode::InvalidToken)) };
        if expires <= now {
            return Ok(Err(ErrorCode::ExpiredToken));
        }
        let enrolled = enroll(&connection, account_id, device, now)?;
        if enrolled.is_ok() {
            connection.execute("DELETE FROM enrollment_tokens WHERE token_hash = ?1", [&hash])?;
        }
        Ok(enrolled)
    }

    pub fn add_web_session(&self, token: &str, account_id: i64, expires: u64) -> rusqlite::Result<()> {
        self.connection().execute(
            "INSERT INTO web_sessions (token_hash, account_id, expires) VALUES (?1, ?2, ?3)",
            params![secret_hash(token), account_id, expires],
        )?;
        Ok(())
    }

    pub fn web_session(&self, token: &str, now: u64) -> rusqlite::Result<Option<i64>> {
        self.connection()
            .query_row(
                "SELECT account_id FROM web_sessions WHERE token_hash = ?1 AND expires > ?2",
                params![secret_hash(token), now],
                |row| row.get(0),
            )
            .optional()
    }

    pub fn remove_web_session(&self, token: &str) -> rusqlite::Result<()> {
        self.connection().execute("DELETE FROM web_sessions WHERE token_hash = ?1", [secret_hash(token)])?;
        Ok(())
    }

    /// Removes expired device codes, enrollment tokens, and web sessions.
    pub fn purge(&self, now: u64) -> rusqlite::Result<()> {
        let connection = self.connection();
        connection.execute("DELETE FROM device_codes WHERE expires <= ?1", [now])?;
        connection.execute("DELETE FROM enrollment_tokens WHERE expires <= ?1", [now])?;
        connection.execute("DELETE FROM web_sessions WHERE expires <= ?1", [now])?;
        Ok(())
    }
}
