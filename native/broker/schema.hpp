// SPDX-License-Identifier: MPL-2.0
#pragma once
namespace arc::broker {
inline constexpr char schema[]=R"sql(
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
)sql";
}
