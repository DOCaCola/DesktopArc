// SPDX-License-Identifier: MPL-2.0

//! A headless sender and receiver on arc-transport for tests over emulated
//! network links. The sender stands in for the host. Its encoder target
//! follows the bandwidth estimate as on the host, the send budget pauses its
//! capture, and keyframe requests reach its encoder model. The receiver
//! stands in for the client, with the client's handling of incomplete frames
//! and keyframe requests. The receiver writes a report with frame rate,
//! latency, intervals, and freezes per phase of the scene.

mod receive;
mod report;
mod scene;
mod send;
mod signal;
mod summary;

use clap::Parser;
use tracing_subscriber::EnvFilter;

#[derive(Parser)]
#[command(about = "Sender and receiver on arc-transport for emulated network links")]
enum Command {
    /// Waits for the receiver and streams a scene to it, like a host.
    Send(send::Args),
    /// Connects to the sender and reports what arrived, like a client.
    Receive(receive::Args),
    /// Prints the means over the runs in result folders as a markdown table.
    Summarize(summary::Args),
}

fn main() -> anyhow::Result<()> {
    let filter = EnvFilter::try_from_env("ARC_LINKSIM_LOG").unwrap_or_else(|_| EnvFilter::new("info"));
    tracing_subscriber::fmt().with_env_filter(filter).with_ansi(false).with_writer(std::io::stderr).init();
    match Command::parse() {
        Command::Send(args) => send::run(args),
        Command::Receive(args) => receive::run(args),
        Command::Summarize(args) => summary::run(args),
    }
}

/// Microseconds since the Unix epoch. Sender and receiver share the clock
/// when they run on one machine, so the difference is the frame's latency.
fn unix_us() -> u64 {
    std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).expect("a clock after 1970").as_micros() as u64
}
