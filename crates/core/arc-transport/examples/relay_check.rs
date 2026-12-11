// SPDX-License-Identifier: MPL-2.0

//! Connects two transports in this process through STUN and TURN servers
//! and reports the route each side chose, design document 19.
//!
//! cargo run -p arc-transport --example relay_check -- relay \
//!     'turn:192.0.2.10:3478?transport=udp' user password
//!
//! `ARC_PROXY` sets the HTTP proxy, `ARC_PORT_MAPPING` asks the router for
//! port mappings, and `RUST_LOG` filters the log.

use std::time::{Duration, Instant};

use arc_proto::channel::Channel;
use arc_transport::{CandidatePolicy, IceServer, Transport, TransportConfig, TransportEvent};

fn main() {
    tracing_subscriber::fmt()
        .with_env_filter(tracing_subscriber::EnvFilter::try_from_default_env().unwrap_or_else(|_| "info".into()))
        .init();
    let mut args = std::env::args().skip(1);
    let policy = match args.next().as_deref() {
        Some("all") => CandidatePolicy::All,
        Some("direct") => CandidatePolicy::DirectOnly,
        Some("relay") => CandidatePolicy::RelayOnly,
        _ => panic!("usage: relay_check all|direct|relay [URL USER PASSWORD]..."),
    };
    let rest: Vec<String> = args.collect();
    let ice_servers: Vec<IceServer> = rest
        .chunks(3)
        .map(|server| IceServer {
            url: server[0].clone(),
            username: server.get(1).cloned().unwrap_or_default(),
            credential: server.get(2).cloned().unwrap_or_default(),
        })
        .collect();
    let config = TransportConfig {
        ice_ports: 0..=0,
        initial_bitrate_kbps: 2_000,
        ice_servers,
        candidate_policy: policy,
        port_mapping: std::env::var_os("ARC_PORT_MAPPING").is_some(),
        proxy: std::env::var("ARC_PROXY").ok(),
    };
    let offerer = Transport::start(config.clone()).expect("first transport");
    let answerer = Transport::start(config).expect("second transport");
    let offer = offerer.create_channel_offer().expect("offer");
    let answer = answerer.accept_offer(offer).expect("answer");
    offerer.accept_answer(answer).expect("answer accepted");

    let started = Instant::now();
    let mut received = false;
    let mut routes = [None, None];
    while started.elapsed() < Duration::from_secs(20) && !(received && routes.iter().all(Option::is_some)) {
        for (side, (transport, peer)) in [(&offerer, &answerer), (&answerer, &offerer)].into_iter().enumerate() {
            while let Ok(event) = transport.events().try_recv() {
                match event {
                    TransportEvent::LocalCandidate(candidate) => {
                        println!("{:>6} ms side {side} candidate {candidate:?}", started.elapsed().as_millis());
                        peer.add_remote_candidate(candidate).expect("candidate");
                    }
                    TransportEvent::ChannelOpen(Channel::Control) if side == 0 => {
                        println!("{:>6} ms control channel open", started.elapsed().as_millis());
                        transport.send(Channel::Control, b"hello through the relay".to_vec()).expect("send");
                    }
                    TransportEvent::ChannelData(Channel::Control, data) => {
                        println!(
                            "{:>6} ms side {side} got {:?}",
                            started.elapsed().as_millis(),
                            String::from_utf8_lossy(&data)
                        );
                        received = true;
                    }
                    TransportEvent::Path(path) => {
                        if let Some(route) = path.route {
                            if routes[side].is_none() {
                                println!(
                                    "{:>6} ms side {side} route {} -> {} over {}, relay {:?}",
                                    started.elapsed().as_millis(),
                                    route.local,
                                    route.remote,
                                    route.protocol,
                                    route.relay
                                );
                            }
                            routes[side] = Some(route);
                        }
                    }
                    TransportEvent::Connected => {
                        println!("{:>6} ms side {side} connected", started.elapsed().as_millis())
                    }
                    _ => {}
                }
            }
        }
        std::thread::sleep(Duration::from_millis(5));
    }
    println!("{}", if received { "data channel works" } else { "no data within 20 s" });
}
