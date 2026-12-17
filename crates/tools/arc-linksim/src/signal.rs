// SPDX-License-Identifier: MPL-2.0

//! Signaling between sender and receiver as JSON lines over TCP.

use std::io::{BufRead, BufReader, Write};
use std::net::TcpStream;

use crossbeam_channel::Receiver;
use serde::{Deserialize, Serialize};

use crate::report::SenderReport;

#[derive(Debug, Serialize, Deserialize)]
#[serde(tag = "kind", rename_all = "snake_case")]
pub enum Signal {
    Offer {
        sdp: String,
    },
    Answer {
        sdp: String,
    },
    Candidate {
        candidate: Option<String>,
    },
    /// The scene ended. The receiver writes its report and quits.
    Finished {
        report: SenderReport,
    },
}

pub struct SignalLink {
    stream: TcpStream,
    incoming: Receiver<Signal>,
}

impl SignalLink {
    /// Reads signals on a thread of its own. The channel closes when the
    /// peer disconnects.
    pub fn new(stream: TcpStream) -> anyhow::Result<SignalLink> {
        stream.set_nodelay(true)?;
        let reader = BufReader::new(stream.try_clone()?);
        let (sender, incoming) = crossbeam_channel::unbounded();
        std::thread::spawn(move || {
            for line in reader.lines() {
                let Ok(line) = line else { break };
                match serde_json::from_str(&line) {
                    Ok(signal) => {
                        if sender.send(signal).is_err() {
                            break;
                        }
                    }
                    Err(error) => tracing::error!(%error, "unreadable signal"),
                }
            }
        });
        Ok(SignalLink { stream, incoming })
    }

    pub fn send(&self, signal: &Signal) -> anyhow::Result<()> {
        let mut line = serde_json::to_vec(signal)?;
        line.push(b'\n');
        (&self.stream).write_all(&line)?;
        Ok(())
    }

    pub fn incoming(&self) -> &Receiver<Signal> {
        &self.incoming
    }
}
