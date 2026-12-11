// SPDX-License-Identifier: MPL-2.0

//! Connected devices, host presence, and the sessions between clients and
//! hosts, design document 19.

use std::collections::{HashMap, VecDeque};
use std::sync::{Arc, Mutex, MutexGuard};
use std::time::{Duration, Instant};

use arc_broker_proto::{
    Account, ClientEntry, ConnectFailure, ConnectionMode, DeviceRole, ForwardedSignal, FromBroker, HostEntry, ToBroker,
};
use tokio::sync::mpsc::UnboundedSender;

use crate::config::RelayConfig;
use crate::relays::relays_for;
use crate::store::{DeviceRecord, Store};
use crate::unix_now;

/// How long the broker keeps a session after one side's connection drops.
pub const RESUME_TIME: Duration = Duration::from_secs(120);
/// How many signals the broker holds for a side that is away.
pub const HELD_SIGNALS: usize = 64;
const CONNECT_WINDOW: Duration = Duration::from_secs(60);
const DEVICE_CONNECTS: usize = 10;
const ACCOUNT_CONNECTS: usize = 30;

/// What the hub asks a device's connection task to do.
#[derive(Debug)]
pub enum Outgoing {
    Message(FromBroker),
    /// Close the connection with this reason.
    Close(&'static str),
}

struct Connection {
    id: u64,
    record: DeviceRecord,
    account: Account,
    protocol_major: u32,
    outgoing: UnboundedSender<Outgoing>,
}

impl Connection {
    fn send(&self, message: FromBroker) {
        // The receiver is gone only while the connection task ends, and
        // `Hub::detach` cleans up after it.
        self.outgoing.send(Outgoing::Message(message)).ok();
    }
}

/// A side whose broker connection dropped, with the signals for it.
struct Away {
    since: Instant,
    held: VecDeque<ForwardedSignal>,
}

struct Side {
    device_id: String,
    away: Option<Away>,
}

struct Session {
    sides: [Side; 2],
    /// A `bye` waits among the held signals, and the session ends once it
    /// is delivered.
    closing: bool,
}

impl Session {
    fn index(&self, device_id: &str) -> Option<usize> {
        self.sides.iter().position(|side| side.device_id == device_id)
    }
}

#[derive(Default)]
struct Presence {
    users: Vec<String>,
    user_count: u32,
}

#[derive(Default)]
struct State {
    connections: HashMap<String, Connection>,
    presence: HashMap<String, Presence>,
    sessions: HashMap<String, Session>,
    /// Times of recent `connect` requests per client device and per account.
    connects: HashMap<String, VecDeque<Instant>>,
    next_connection: u64,
}

impl State {
    fn host_entry(&self, record: &DeviceRecord) -> HostEntry {
        let online = self.connections.contains_key(&record.device_id);
        let presence = self.presence.get(&record.device_id);
        HostEntry {
            device_id: record.device_id.clone(),
            name: record.name.clone(),
            platform: record.platform.clone(),
            key: record.key.clone(),
            online,
            last_seen: if online { None } else { record.last_seen },
            users: presence.map(|presence| presence.users.clone()).unwrap_or_default(),
            user_count: presence.map_or(0, |presence| presence.user_count),
        }
    }

    fn send_to_clients(&self, account_id: i64, message: impl Fn() -> FromBroker) {
        self.connections
            .values()
            .filter(|connection| {
                connection.record.account_id == account_id && connection.record.role == DeviceRole::Client
            })
            .for_each(|connection| connection.send(message()));
    }

    fn host_changed(&self, record: &DeviceRecord) {
        let entry = self.host_entry(record);
        self.send_to_clients(record.account_id, || FromBroker::HostChanged { host: entry.clone() });
    }

    fn send(&self, device_id: &str, message: FromBroker) {
        if let Some(connection) = self.connections.get(device_id) {
            connection.send(message);
        }
    }

    /// Records a `connect` request against `key`. Returns the seconds until
    /// the next request may pass when the window is full.
    fn over_limit(&mut self, key: String, limit: usize, now: Instant) -> Option<u32> {
        let times = self.connects.entry(key).or_default();
        while times.front().is_some_and(|time| now.duration_since(*time) >= CONNECT_WINDOW) {
            times.pop_front();
        }
        if times.len() >= limit {
            let wait = CONNECT_WINDOW - now.duration_since(times[0]);
            return Some(wait.as_secs_f64().ceil() as u32);
        }
        times.push_back(now);
        None
    }

    /// Ends a session and tells each side that is connected.
    fn end_session(&mut self, session_id: &str) {
        let Some(session) = self.sessions.remove(session_id) else { return };
        for side in session.sides.iter().filter(|side| side.away.is_none()) {
            self.send(&side.device_id, FromBroker::SessionEnded { session_id: session_id.to_string() });
        }
    }
}

pub struct Hub {
    store: Arc<Store>,
    relays: Option<RelayConfig>,
    state: Mutex<State>,
}

impl Hub {
    pub fn new(store: Arc<Store>, relays: Option<RelayConfig>) -> Hub {
        Hub { store, relays, state: Mutex::default() }
    }

    pub fn store(&self) -> &Store {
        &self.store
    }

    fn state(&self) -> MutexGuard<'_, State> {
        self.state.lock().expect("a hub operation panicked")
    }

    pub fn is_online(&self, device_id: &str) -> bool {
        self.state().connections.contains_key(device_id)
    }

    /// Registers an authenticated device, sends it `welcome`, and returns
    /// the connection's ID for [`Hub::detach`]. A newer connection of the
    /// same device replaces the older one.
    pub fn attach(
        &self,
        record: DeviceRecord,
        account: Account,
        protocol_major: u32,
        outgoing: UnboundedSender<Outgoing>,
    ) -> rusqlite::Result<u64> {
        let devices = self.store.devices(record.account_id)?;
        let relays = relays_for(self.relays.as_ref(), &record.device_id, unix_now());
        let mut state = self.state();
        state.next_connection += 1;
        let connection = Connection { id: state.next_connection, record, account, protocol_major, outgoing };
        connection.send(FromBroker::Welcome {
            device_id: connection.record.device_id.clone(),
            account: connection.account.clone(),
            relays,
        });
        if connection.record.role == DeviceRole::Client {
            let hosts = devices
                .iter()
                .filter(|device| device.role == DeviceRole::Host)
                .map(|device| state.host_entry(device))
                .collect();
            connection.send(FromBroker::Hosts { hosts });
        }
        let id = connection.id;
        let record = connection.record.clone();
        if let Some(replaced) = state.connections.insert(record.device_id.clone(), connection) {
            replaced.outgoing.send(Outgoing::Close("a newer connection of the device replaced this one")).ok();
        }
        if record.role == DeviceRole::Host {
            state.host_changed(&record);
        }
        tracing::info!(device = record.device_id, role = ?record.role, name = record.name, "device connected");
        Ok(id)
    }

    /// Removes a connection that ended. Its sessions wait `RESUME_TIME` for
    /// the device to come back.
    pub fn detach(&self, device_id: &str, connection_id: u64) -> rusqlite::Result<()> {
        let mut state = self.state();
        if state.connections.get(device_id).is_none_or(|connection| connection.id != connection_id) {
            return Ok(());
        }
        let connection = state.connections.remove(device_id).expect("the connection was just found");
        let now = Instant::now();
        for session in state.sessions.values_mut() {
            if let Some(index) = session.index(device_id) {
                session.sides[index].away = Some(Away { since: now, held: VecDeque::new() });
            }
        }
        let last_seen = unix_now();
        self.store.set_last_seen(device_id, last_seen)?;
        if connection.record.role == DeviceRole::Host {
            state.presence.remove(device_id);
            state.host_changed(&DeviceRecord { last_seen: Some(last_seen), ..connection.record });
        }
        tracing::info!(device = device_id, "device disconnected");
        Ok(())
    }

    /// Removes a device from its account and closes its connection.
    pub fn remove_device(&self, device_id: &str) -> rusqlite::Result<Option<DeviceRecord>> {
        let Some(record) = self.store.remove_device(device_id)? else { return Ok(None) };
        self.forget(&record);
        Ok(Some(record))
    }

    /// Applies the removals that other processes, such as
    /// `arc-broker device remove`, recorded in the store.
    pub fn apply_removals(&self) -> rusqlite::Result<()> {
        for record in self.store.take_removals()? {
            self.forget(&record);
        }
        Ok(())
    }

    /// Closes a removed device's connection, ends its sessions, and tells
    /// the account's clients when it was a host.
    fn forget(&self, record: &DeviceRecord) {
        let device_id = record.device_id.as_str();
        let mut state = self.state();
        if let Some(connection) = state.connections.remove(device_id) {
            connection.outgoing.send(Outgoing::Close("the device was removed from its account")).ok();
        }
        state.presence.remove(device_id);
        let sessions: Vec<String> = state
            .sessions
            .iter()
            .filter(|(_, session)| session.index(device_id).is_some())
            .map(|(session_id, _)| session_id.clone())
            .collect();
        for session_id in sessions {
            state.end_session(&session_id);
        }
        if record.role == DeviceRole::Host {
            let removed = record.device_id.clone();
            state.send_to_clients(record.account_id, || FromBroker::HostRemoved { device_id: removed.clone() });
        }
        tracing::info!(device = device_id, "device removed");
    }

    /// Handles a message from an authenticated device. Messages that reach the
    /// hub after the connection was replaced or its device removed are dropped.
    pub fn handle(&self, device_id: &str, connection_id: u64, message: ToBroker) -> rusqlite::Result<()> {
        if self.state().connections.get(device_id).is_none_or(|connection| connection.id != connection_id) {
            return Ok(());
        }
        match message {
            ToBroker::Authenticate { .. } => {
                tracing::warn!(device = device_id, "authenticate after authentication");
            }
            ToBroker::Resume { session_ids } => self.resume(device_id, session_ids),
            ToBroker::Connect { request_id, host, mode } => self.connect(device_id, request_id, &host, mode)?,
            ToBroker::Signal { session_id, signal } => self.signal(device_id, session_id, signal),
            ToBroker::Presence { users, user_count } => self.presence(device_id, users, user_count),
            ToBroker::Leave => {
                self.remove_device(device_id)?;
            }
        }
        Ok(())
    }

    fn resume(&self, device_id: &str, session_ids: Vec<String>) {
        let mut state = self.state();
        for session_id in session_ids {
            let Some(session) = state.sessions.get_mut(&session_id) else {
                state.send(device_id, FromBroker::SessionEnded { session_id });
                continue;
            };
            let Some(index) = session.index(device_id) else {
                state.send(device_id, FromBroker::SessionEnded { session_id });
                continue;
            };
            let held = session.sides[index].away.take().map(|away| away.held).unwrap_or_default();
            let closing = session.closing;
            for signal in held {
                state.send(device_id, FromBroker::Signal { session_id: session_id.clone(), signal });
            }
            if closing {
                state.sessions.remove(&session_id);
            }
        }
    }

    fn connect(&self, client_id: &str, request_id: u32, host_id: &str, mode: ConnectionMode) -> rusqlite::Result<()> {
        let host = self.store.device(host_id)?;
        let now = unix_now();
        let mut state = self.state();
        let client = &state.connections[client_id];
        if client.record.role != DeviceRole::Client {
            tracing::warn!(device = client_id, "connect from a host");
            return Ok(());
        }
        let account_id = client.record.account_id;
        let failed = |reason, retry_after, update_side| FromBroker::ConnectFailed {
            request_id,
            reason,
            retry_after,
            update_side,
        };
        let instant = Instant::now();
        let device_wait = state.over_limit(format!("device {client_id}"), DEVICE_CONNECTS, instant);
        let account_wait = state.over_limit(format!("account {account_id}"), ACCOUNT_CONNECTS, instant);
        if let Some(wait) = device_wait.max(account_wait) {
            state.send(client_id, failed(ConnectFailure::RateLimited, Some(wait), None));
            return Ok(());
        }
        let Some(host) = host.filter(|host| host.account_id == account_id && host.role == DeviceRole::Host) else {
            state.send(client_id, failed(ConnectFailure::UnknownHost, None, None));
            return Ok(());
        };
        let Some(host_connection) = state.connections.get(&host.device_id) else {
            state.send(client_id, failed(ConnectFailure::Offline, None, None));
            return Ok(());
        };
        let client = &state.connections[client_id];
        if host_connection.protocol_major != client.protocol_major {
            let update_side = if client.protocol_major < host_connection.protocol_major {
                DeviceRole::Client
            } else {
                DeviceRole::Host
            };
            state.send(client_id, failed(ConnectFailure::Version, None, Some(update_side)));
            return Ok(());
        }

        let session_id = data_encoding::HEXLOWER.encode(&rand::random::<[u8; 16]>());
        host_connection.send(FromBroker::Incoming {
            session_id: session_id.clone(),
            client: ClientEntry {
                device_id: client.record.device_id.clone(),
                key: client.record.key.clone(),
                name: client.record.name.clone(),
                account_name: client.account.display_name.clone(),
            },
            mode,
            relays: relays_for(self.relays.as_ref(), &host.device_id, now),
        });
        client.send(FromBroker::Session {
            request_id,
            session_id: session_id.clone(),
            host: host.device_id.clone(),
            relays: relays_for(self.relays.as_ref(), client_id, now),
        });
        let side = |device_id: &str| Side { device_id: device_id.to_string(), away: None };
        state
            .sessions
            .insert(session_id.clone(), Session { sides: [side(client_id), side(&host.device_id)], closing: false });
        tracing::info!(session = session_id, client = client_id, host = host.device_id, "session started");
        Ok(())
    }

    fn signal(&self, from: &str, session_id: String, signal: ForwardedSignal) {
        let mut state = self.state();
        let Some(index) = state.sessions.get(&session_id).and_then(|session| session.index(from)) else {
            state.send(from, FromBroker::SessionEnded { session_id });
            return;
        };
        let bye = signal.get("type").and_then(|kind| kind.as_str()) == Some("bye");
        let session = state.sessions.get_mut(&session_id).expect("the session was just found");
        let other = &mut session.sides[1 - index];
        let Some(away) = &mut other.away else {
            let other = other.device_id.clone();
            state.send(&other, FromBroker::Signal { session_id: session_id.clone(), signal });
            if bye {
                state.sessions.remove(&session_id);
                tracing::info!(session = session_id, "session ended");
            }
            return;
        };
        if away.held.len() < HELD_SIGNALS {
            away.held.push_back(signal);
            session.closing |= bye;
            return;
        }
        tracing::info!(session = session_id, "too many signals for a side that is away");
        state.end_session(&session_id);
    }

    fn presence(&self, host_id: &str, users: Vec<String>, user_count: u32) {
        let mut state = self.state();
        let record = state.connections[host_id].record.clone();
        if record.role != DeviceRole::Host {
            tracing::warn!(device = host_id, "presence from a client");
            return;
        }
        state.presence.insert(host_id.to_string(), Presence { users, user_count });
        state.host_changed(&record);
    }

    /// Ends sessions whose side stayed away for `RESUME_TIME` and forgets
    /// old `connect` requests.
    pub fn sweep(&self) {
        let now = Instant::now();
        let mut state = self.state();
        let expired: Vec<String> = state
            .sessions
            .iter()
            .filter(|(_, session)| {
                session.sides.iter().any(|side| side.away.as_ref().is_some_and(|away| now - away.since >= RESUME_TIME))
            })
            .map(|(session_id, _)| session_id.clone())
            .collect();
        for session_id in expired {
            tracing::info!(session = session_id, "session ended after a side stayed away");
            state.end_session(&session_id);
        }
        state.connects.retain(|_, times| times.back().is_some_and(|time| now - *time < CONNECT_WINDOW));
    }
}
