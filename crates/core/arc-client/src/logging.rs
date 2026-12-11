// SPDX-License-Identifier: MPL-2.0

//! A tracing layer that writes to the unified log of macOS.
//!
//! macOS stores messages of the default level and above, and drops info
//! messages unless a logging profile turns them on. The core's info
//! messages mark the steps of a session that a bug report needs, so they
//! go out at the default level, as `log` crate messages do in `oslog`.

use std::fmt::{Debug, Write};

use oslog::{Level, OsLog};
use tracing::field::{Field, Visit};
use tracing::{Event, Subscriber};
use tracing_subscriber::layer::{Context, Layer};

pub struct SystemLog {
    log: OsLog,
}

impl SystemLog {
    pub fn new(subsystem: &str, category: &str) -> SystemLog {
        SystemLog { log: OsLog::new(subsystem, category) }
    }
}

impl<S: Subscriber> Layer<S> for SystemLog {
    fn on_event(&self, event: &Event<'_>, _context: Context<'_, S>) {
        let level = match *event.metadata().level() {
            tracing::Level::ERROR | tracing::Level::WARN => Level::Error,
            tracing::Level::INFO => Level::Default,
            tracing::Level::DEBUG => Level::Info,
            tracing::Level::TRACE => Level::Debug,
        };
        let mut message = Message::default();
        event.record(&mut message);
        self.log.with_level(level, &message.text);
    }
}

/// The event's message followed by its other fields as `name=value`.
#[derive(Default)]
struct Message {
    text: String,
}

impl Visit for Message {
    fn record_debug(&mut self, field: &Field, value: &dyn Debug) {
        if field.name() == "message" {
            self.text.insert_str(0, &format!("{value:?}"));
        } else {
            // Writing to a String cannot fail.
            write!(self.text, " {}={value:?}", field.name()).unwrap();
        }
    }

    fn record_str(&mut self, field: &Field, value: &str) {
        if field.name() == "message" {
            self.text.insert_str(0, value);
        } else {
            write!(self.text, " {}={value}", field.name()).unwrap();
        }
    }
}
