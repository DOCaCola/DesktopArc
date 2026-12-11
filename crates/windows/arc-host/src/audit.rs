// SPDX-License-Identifier: MPL-2.0

//! The local audit log, design document 06. Each line is one JSON object
//! with the time, the event, and its fields. Clipboard entries name formats
//! and never carry content.

use std::fs::{File, OpenOptions};
use std::io::Write;
use std::path::Path;
use std::time::{SystemTime, UNIX_EPOCH};

use serde_json::{Map, Value};

pub struct AuditLog {
    file: File,
}

impl AuditLog {
    pub fn open(path: &Path) -> std::io::Result<AuditLog> {
        Ok(AuditLog { file: OpenOptions::new().create(true).append(true).open(path)? })
    }

    /// Appends an entry. `fields` is a JSON object whose keys join the entry.
    pub fn record(&mut self, event: &str, fields: Value) {
        let mut entry = Map::new();
        entry.insert("time".into(), Value::from(unix_time()));
        entry.insert("event".into(), Value::from(event));
        if let Value::Object(fields) = fields {
            entry.extend(fields);
        }
        if let Err(error) = writeln!(self.file, "{}", Value::Object(entry)) {
            tracing::error!(%error, event, "audit log write failed");
        }
    }
}

/// Seconds since the Unix epoch.
pub fn unix_time() -> u64 {
    SystemTime::now().duration_since(UNIX_EPOCH).map_or(0, |elapsed| elapsed.as_secs())
}
