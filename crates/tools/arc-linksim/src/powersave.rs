// SPDX-License-Identifier: MPL-2.0

//! Wi-Fi power save on the downlink. A station whose radio carried nothing
//! for a while goes to sleep, and the access point holds the packets for it
//! until the radio wakes for the next beacon. Packets that come while some
//! are held go out with them. This stage takes the sender's UDP packets from
//! a netfilter queue and holds them that way before they enter the emulated
//! link.

use std::collections::VecDeque;
use std::io::ErrorKind;
use std::time::{Duration, Instant};

use anyhow::Context;
use nfq::{Message, Queue, Verdict};
use rustix::event::{PollFd, PollFlags, Timespec, poll};

/// The netfilter queue that linksim.sh sends the sender's UDP packets to.
const QUEUE_NUM: u16 = 0;

/// Room for about 300 ms of full packets at 50 Mbps.
const QUEUE_MAX_LEN: u32 = 4096;

#[derive(clap::Args)]
pub struct Args {
    /// Time without packets after which the radio sleeps, in ms.
    #[arg(long)]
    sleep_ms: f64,
    /// Interval of the beacons that wake the sleeping radio, in ms.
    #[arg(long)]
    beacon_ms: f64,
}

pub fn run(args: Args) -> anyhow::Result<()> {
    let mut queue = Queue::open().context("opening the netfilter queue")?;
    queue.bind(QUEUE_NUM)?;
    queue.set_queue_max_len(QUEUE_NUM, QUEUE_MAX_LEN)?;
    queue.set_nonblocking(true);
    let start = Instant::now();
    let sleep = Duration::from_secs_f64(args.sleep_ms / 1000.0);
    let beacon_s = args.beacon_ms / 1000.0;
    let mut held: VecDeque<(Instant, Message)> = VecDeque::new();
    let mut last_release = start;
    loop {
        let now = Instant::now();
        while held.front().is_some_and(|(release, _)| *release <= now) {
            let (_, mut message) = held.pop_front().expect("a held packet");
            message.set_verdict(Verdict::Accept);
            queue.verdict(message)?;
        }
        let timeout = match held.front() {
            Some((release, _)) => Some(Timespec::try_from(release.saturating_duration_since(now))?),
            None => None,
        };
        poll(&mut [PollFd::new(&queue, PollFlags::IN)], timeout.as_ref())?;

        loop {
            let mut message = match queue.recv() {
                Ok(message) => message,
                Err(error) if error.kind() == ErrorKind::WouldBlock => break,
                Err(error) => return Err(error.into()),
            };
            let now = Instant::now();
            let release = match held.back() {
                Some((release, _)) => *release,
                None if now - last_release >= sleep => {
                    let beacons = ((now - start).as_secs_f64() / beacon_s).ceil();
                    let wake = start + Duration::from_secs_f64(beacons * beacon_s);
                    tracing::info!(
                        wait_ms = (wake - now).as_secs_f64() * 1000.0,
                        "the radio sleeps until the next beacon"
                    );
                    wake
                }
                None => now,
            };
            last_release = release;
            if release <= now {
                message.set_verdict(Verdict::Accept);
                queue.verdict(message)?;
            } else {
                held.push_back((release, message));
            }
        }
    }
}
