// SPDX-License-Identifier: MPL-2.0

//! Transfers between two sides that hand each other their messages.

use std::fs;
use std::path::{Path, PathBuf};

use arc_files::{Direction, FileTransfers, ReceivePolicy, TransferEvent, TransferId};
use arc_proto::Message;
use arc_proto::v1::FileRefusal;

/// Two sides and the events each reported apart from its messages.
struct Pair {
    sender: FileTransfers,
    receiver: FileTransfers,
    sender_events: Vec<TransferEvent>,
    receiver_events: Vec<TransferEvent>,
}

impl Pair {
    fn new(folder: &Path) -> Pair {
        Pair {
            sender: FileTransfers::new(ReceivePolicy::Refused { reason: FileRefusal::Off, message: "off".into() }),
            receiver: FileTransfers::new(ReceivePolicy::Allowed { folder: folder.to_path_buf(), max_bytes: 0 }),
            sender_events: Vec::new(),
            receiver_events: Vec::new(),
        }
    }

    /// Delivers messages both ways until neither side has one left.
    fn run(&mut self, from_sender: Vec<TransferEvent>) {
        let mut to_receiver = self.keep_sender_events(from_sender);
        while !to_receiver.is_empty() {
            let to_sender: Vec<Vec<u8>> = to_receiver.iter().flat_map(|data| self.deliver_to_receiver(data)).collect();
            to_receiver = to_sender.iter().flat_map(|data| self.deliver_to_sender(data)).collect();
        }
    }

    /// Delivers the receiver's messages, such as a request, and runs what follows.
    fn run_from_receiver(&mut self, from_receiver: Vec<TransferEvent>) {
        let to_sender = self.keep_receiver_events(from_receiver);
        let mut answers = Vec::new();
        for data in to_sender {
            let events = self.sender.peer_message(&data).expect("decodes");
            answers.extend(events);
        }
        self.run(answers);
    }

    /// Hands the receiver a message and returns its answers.
    fn deliver_to_receiver(&mut self, data: &[u8]) -> Vec<Vec<u8>> {
        let events = self.receiver.peer_message(data).expect("decodes");
        self.keep_receiver_events(events)
    }

    /// Hands the sender a message and returns its answers.
    fn deliver_to_sender(&mut self, data: &[u8]) -> Vec<Vec<u8>> {
        let events = self.sender.peer_message(data).expect("decodes");
        self.keep_sender_events(events)
    }

    fn keep_sender_events(&mut self, events: Vec<TransferEvent>) -> Vec<Vec<u8>> {
        split(events, &mut self.sender_events)
    }

    fn keep_receiver_events(&mut self, events: Vec<TransferEvent>) -> Vec<Vec<u8>> {
        split(events, &mut self.receiver_events)
    }
}

/// Encodes the messages for the peer and keeps the other events.
fn split(events: Vec<TransferEvent>, kept: &mut Vec<TransferEvent>) -> Vec<Vec<u8>> {
    let mut messages = Vec::new();
    for event in events {
        match event {
            TransferEvent::Send(message) => messages.push(message.encode_to_vec()),
            event => kept.push(event),
        }
    }
    messages
}

fn sending(number: u64) -> TransferId {
    TransferId { direction: Direction::Sending, number }
}

fn receiving(number: u64) -> TransferId {
    TransferId { direction: Direction::Receiving, number }
}

/// Bytes that differ from one position to the next, so a misplaced chunk shows.
fn pattern(length: usize) -> Vec<u8> {
    (0..length).map(|index| (index * 7 + index / 251) as u8).collect()
}

fn finished_paths(events: &[TransferEvent], id: TransferId) -> Vec<PathBuf> {
    events
        .iter()
        .find_map(|event| match event {
            TransferEvent::Finished { id: finished, paths } if *finished == id => Some(paths.clone()),
            _ => None,
        })
        .unwrap_or_else(|| panic!("{id:?} finished, events {events:?}"))
}

#[test]
fn a_folder_and_files_arrive_intact() {
    let source = tempfile::tempdir().unwrap();
    let destination = tempfile::tempdir().unwrap();
    let album = source.path().join("Album");
    fs::create_dir_all(album.join("Empty")).unwrap();
    fs::create_dir_all(album.join("Raw")).unwrap();
    let large = pattern(3 * 1024 * 1024 + 12345);
    fs::write(album.join("Raw").join("large.bin"), &large).unwrap();
    fs::write(album.join("notes.txt"), "notes").unwrap();
    fs::write(source.path().join("empty.txt"), "").unwrap();

    let mut pair = Pair::new(destination.path());
    let events = pair.sender.send(&[album.clone(), source.path().join("empty.txt")]).unwrap();
    pair.run(events);

    let paths = finished_paths(&pair.receiver_events, receiving(1));
    assert_eq!(paths, vec![destination.path().join("Album"), destination.path().join("empty.txt")]);
    finished_paths(&pair.sender_events, sending(1));
    let arrived = destination.path().join("Album");
    assert_eq!(fs::read(arrived.join("Raw").join("large.bin")).unwrap(), large);
    assert_eq!(fs::read_to_string(arrived.join("notes.txt")).unwrap(), "notes");
    assert!(arrived.join("Empty").is_dir());
    assert_eq!(fs::read(destination.path().join("empty.txt")).unwrap(), b"");
    let progress = pair.sender_events.iter().filter(|event| matches!(event, TransferEvent::Progress { .. })).count();
    assert!(progress >= 3, "acknowledged once per megabyte, events {:?}", pair.sender_events);
    let modified = |path: &Path| fs::metadata(path).unwrap().modified().unwrap();
    let difference = modified(&album.join("notes.txt")).duration_since(modified(&arrived.join("notes.txt")));
    assert!(difference.map_or(true, |difference| difference.as_millis() < 1));
}

#[test]
fn items_that_exist_get_numbered_names() {
    let source = tempfile::tempdir().unwrap();
    let destination = tempfile::tempdir().unwrap();
    fs::write(source.path().join("Report.pdf"), "new").unwrap();
    fs::write(destination.path().join("Report.pdf"), "old").unwrap();

    let mut pair = Pair::new(destination.path());
    let events = pair.sender.send(&[source.path().join("Report.pdf")]).unwrap();
    pair.run(events);

    let paths = finished_paths(&pair.receiver_events, receiving(1));
    assert_eq!(paths, vec![destination.path().join("Report (2).pdf")]);
    assert_eq!(fs::read_to_string(destination.path().join("Report.pdf")).unwrap(), "old");
    assert_eq!(fs::read_to_string(&paths[0]).unwrap(), "new");
}

#[test]
fn transfers_wait_in_line() {
    let source = tempfile::tempdir().unwrap();
    let destination = tempfile::tempdir().unwrap();
    fs::write(source.path().join("a.txt"), "a").unwrap();
    fs::write(source.path().join("b.txt"), "b").unwrap();

    let mut pair = Pair::new(destination.path());
    let mut events = pair.sender.send(&[source.path().join("a.txt")]).unwrap();
    events.extend(pair.sender.send(&[source.path().join("b.txt")]).unwrap());
    pair.run(events);

    finished_paths(&pair.sender_events, sending(1));
    finished_paths(&pair.sender_events, sending(2));
    assert_eq!(fs::read_to_string(destination.path().join("b.txt")).unwrap(), "b");
}

// The source files carry names that Windows forbids, so only Unix can create them.
#[cfg(unix)]
#[test]
fn names_windows_forbids_arrive_portable_and_links_stay_behind() {
    let source = tempfile::tempdir().unwrap();
    let destination = tempfile::tempdir().unwrap();
    let folder = source.path().join("Notes: December");
    fs::create_dir(&folder).unwrap();
    fs::write(folder.join("a:b.txt"), "colon").unwrap();
    fs::write(folder.join("a_b.txt"), "underscore").unwrap();
    fs::write(folder.join("con.txt"), "device").unwrap();
    std::os::unix::fs::symlink(&folder, folder.join("loop")).unwrap();
    std::os::unix::fs::symlink(folder.join("a_b.txt"), source.path().join("chosen link")).unwrap();

    let mut pair = Pair::new(destination.path());
    let events = pair.sender.send(&[folder.clone(), source.path().join("chosen link")]).unwrap();
    let Some(TransferEvent::Started { names, skipped, .. }) = events.first() else { panic!("started, {events:?}") };
    assert_eq!(names, &vec!["Notes_ December".to_string(), "chosen link".to_string()]);
    assert_eq!(skipped, &vec!["Notes_ December/loop".to_string()]);
    pair.run(events);

    finished_paths(&pair.receiver_events, receiving(1));
    let arrived = destination.path().join("Notes_ December");
    assert_eq!(fs::read_to_string(arrived.join("a_b.txt")).unwrap(), "colon");
    assert_eq!(fs::read_to_string(arrived.join("a_b (2).txt")).unwrap(), "underscore");
    assert_eq!(fs::read_to_string(arrived.join("con_.txt")).unwrap(), "device");
    assert!(!arrived.join("loop").exists());
    assert_eq!(fs::read_to_string(destination.path().join("chosen link")).unwrap(), "underscore");
}

#[test]
fn an_offer_with_a_path_outside_the_folder_is_refused() {
    let destination = tempfile::tempdir().unwrap();
    let mut receiver =
        FileTransfers::new(ReceivePolicy::Allowed { folder: destination.path().to_path_buf(), max_bytes: 0 });
    let offer = arc_proto::v1::FileMessage {
        body: Some(arc_proto::v1::file_message::Body::Offer(arc_proto::v1::FileOffer {
            transfer: 1,
            entries: vec![arc_proto::v1::FileEntry {
                path: "../escape.txt".into(),
                size: 1,
                modified_ms: 0,
                directory: false,
            }],
            total_size: 1,
            request: 0,
        })),
    };
    let events = receiver.peer_message(&offer.encode_to_vec()).unwrap();
    let [TransferEvent::Send(message)] = events.as_slice() else { panic!("one refusal, events {events:?}") };
    let Some(arc_proto::v1::file_message::Body::Refuse(refuse)) = &message.body else {
        panic!("a refusal, {message:?}")
    };
    assert_eq!(refuse.reason(), FileRefusal::BadPath);
    assert_eq!(fs::read_dir(destination.path()).unwrap().count(), 0);
}

#[test]
fn a_refusing_side_fails_the_transfer_with_its_message() {
    let source = tempfile::tempdir().unwrap();
    fs::write(source.path().join("a.txt"), "a").unwrap();
    let mut pair = Pair::new(source.path());
    pair.receiver
        .set_policy(ReceivePolicy::Refused { reason: FileRefusal::NotPermitted, message: "not allowed here".into() });
    let events = pair.sender.send(&[source.path().join("a.txt")]).unwrap();
    pair.run(events);

    let failed = pair.sender_events.iter().find_map(|event| match event {
        TransferEvent::Failed { id, message } if *id == sending(1) => Some(message.clone()),
        _ => None,
    });
    assert!(failed.unwrap().contains("not allowed here"));
}

#[test]
fn a_transfer_larger_than_the_limit_is_refused() {
    let source = tempfile::tempdir().unwrap();
    let destination = tempfile::tempdir().unwrap();
    fs::write(source.path().join("a.bin"), pattern(2000)).unwrap();
    let mut pair = Pair::new(destination.path());
    pair.receiver.set_policy(ReceivePolicy::Allowed { folder: destination.path().to_path_buf(), max_bytes: 1000 });
    let events = pair.sender.send(&[source.path().join("a.bin")]).unwrap();
    pair.run(events);

    assert!(
        pair.sender_events.iter().any(|event| matches!(event, TransferEvent::Failed { id, .. } if *id == sending(1)))
    );
    assert_eq!(fs::read_dir(destination.path()).unwrap().count(), 0);
}

#[test]
fn cancelling_on_the_receiver_removes_what_arrived() {
    let source = tempfile::tempdir().unwrap();
    let destination = tempfile::tempdir().unwrap();
    let folder = source.path().join("Folder");
    fs::create_dir(&folder).unwrap();
    fs::write(folder.join("large.bin"), pattern(20 * 1024 * 1024)).unwrap();

    let mut pair = Pair::new(destination.path());
    let events = pair.sender.send(&[folder]).unwrap();
    // The offer, the acceptance, and the first window of data.
    let offer = pair.keep_sender_events(events);
    let accept = pair.deliver_to_receiver(&offer[0]);
    let data = pair.deliver_to_sender(&accept[0]);
    for message in &data[..4] {
        pair.deliver_to_receiver(message);
    }
    assert_eq!(fs::read_dir(destination.path().join("Folder")).unwrap().count(), 1);

    let events = pair.receiver.cancel(receiving(1));
    let to_sender = pair.keep_receiver_events(events);
    assert!(pair.receiver_events.contains(&TransferEvent::Cancelled { id: receiving(1) }));
    assert_eq!(fs::read_dir(destination.path()).unwrap().count(), 0);

    for message in to_sender {
        pair.deliver_to_sender(&message);
    }
    assert!(
        pair.sender_events.iter().any(|event| matches!(event, TransferEvent::Failed { id, .. } if *id == sending(1)))
    );
}

#[test]
fn a_lost_connection_fails_both_directions() {
    let source = tempfile::tempdir().unwrap();
    let destination = tempfile::tempdir().unwrap();
    fs::write(source.path().join("large.bin"), pattern(20 * 1024 * 1024)).unwrap();

    let mut pair = Pair::new(destination.path());
    let events = pair.sender.send(&[source.path().join("large.bin")]).unwrap();
    let offer = pair.keep_sender_events(events);
    let accept = pair.deliver_to_receiver(&offer[0]);
    let data = pair.deliver_to_sender(&accept[0]);
    pair.deliver_to_receiver(&data[0]);

    let sender_lost = pair.sender.connection_lost();
    let receiver_lost = pair.receiver.connection_lost();
    assert!(matches!(sender_lost.as_slice(), [TransferEvent::Failed { id, .. }] if *id == sending(1)));
    assert!(matches!(receiver_lost.as_slice(), [TransferEvent::Failed { id, .. }] if *id == receiving(1)));
    assert_eq!(fs::read_dir(destination.path()).unwrap().count(), 0);
}

#[test]
fn requested_entries_of_shared_files_merge_into_the_requesters_folder() {
    let source = tempfile::tempdir().unwrap();
    let album = source.path().join("Album");
    fs::create_dir(&album).unwrap();
    fs::write(album.join("a.txt"), pattern(70_000)).unwrap();
    fs::write(album.join("b.txt"), "second").unwrap();
    fs::write(source.path().join("c.txt"), "third").unwrap();
    let cache = tempfile::tempdir().unwrap();
    let mut pair = Pair::new(tempfile::tempdir().unwrap().path());

    let shared = pair.sender.share(&[album, source.path().join("c.txt")]).unwrap();
    let paths: Vec<&str> = shared.list.entries.iter().map(|entry| entry.path.as_str()).collect();
    assert_eq!(paths, ["Album", "Album/a.txt", "Album/b.txt", "c.txt"]);

    let first = pair.receiver.request(1, shared.list.list, vec![2], cache.path().to_path_buf());
    pair.run_from_receiver(first);
    let second = pair.receiver.request(2, shared.list.list, vec![1, 3], cache.path().to_path_buf());
    pair.run_from_receiver(second);

    assert_eq!(fs::read_to_string(cache.path().join("Album/b.txt")).unwrap(), "second");
    assert_eq!(fs::read(cache.path().join("Album/a.txt")).unwrap(), pattern(70_000));
    assert_eq!(fs::read_to_string(cache.path().join("c.txt")).unwrap(), "third");
    assert_eq!(fs::read_dir(cache.path()).unwrap().count(), 2);
    let requests: Vec<Option<u64>> = pair
        .receiver_events
        .iter()
        .filter_map(|event| match event {
            TransferEvent::Started { request, .. } => Some(*request),
            _ => None,
        })
        .collect();
    assert_eq!(requests, [Some(1), Some(2)]);
    assert_eq!(
        finished_paths(&pair.receiver_events, receiving(2)),
        [cache.path().join("Album"), cache.path().join("c.txt")]
    );
}

#[test]
fn a_request_for_a_replaced_list_is_unavailable() {
    let source = tempfile::tempdir().unwrap();
    fs::write(source.path().join("old.txt"), "old").unwrap();
    fs::write(source.path().join("new.txt"), "new").unwrap();
    let cache = tempfile::tempdir().unwrap();
    let mut pair = Pair::new(tempfile::tempdir().unwrap().path());

    let old = pair.sender.share(&[source.path().join("old.txt")]).unwrap();
    pair.sender.share(&[source.path().join("new.txt")]).unwrap();
    let request = pair.receiver.request(7, old.list.list, vec![0], cache.path().to_path_buf());
    pair.run_from_receiver(request);

    assert!(
        matches!(pair.receiver_events.as_slice(), [TransferEvent::Unavailable { request: 7, .. }]),
        "events {:?}",
        pair.receiver_events
    );
    assert_eq!(fs::read_dir(cache.path()).unwrap().count(), 0);
}
