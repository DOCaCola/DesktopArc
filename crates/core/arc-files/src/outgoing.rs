// SPDX-License-Identifier: MPL-2.0

//! The sending side of a transfer. It lists the files and folders as
//! entries and reads the files in order while the receiver keeps up.
//!
//! Names become portable names, which Windows takes, and names that then
//! repeat in a folder, ignoring case as Windows does, get numbers.
//! Symbolic links inside folders stay behind, so a link loop cannot make a
//! transfer endless and no file outside the chosen folders travels. Links
//! that the user chose themselves bring what they point to.

use std::collections::HashSet;
use std::fs::{self, File};
use std::io::{self, Read};
use std::path::{Path, PathBuf};
use std::time::{SystemTime, UNIX_EPOCH};

use arc_proto::v1::file_message::Body;
use arc_proto::v1::{FileChunk, FileEntry, FileEntryDone, FileOffer};
use sha2::{Digest, Sha256};

use crate::path::{PathError, check_name, numbered_name, portable_name};
use crate::{CHUNK_SIZE, SEND_WINDOW};

/// Why files cannot be sent.
#[derive(Debug, thiserror::Error)]
pub enum SendError {
    #[error("{} cannot be read: {source}", path.display())]
    Read { path: PathBuf, source: io::Error },
    #[error("{} cannot be sent: {source}", path.display())]
    Name { path: PathBuf, source: PathError },
    #[error("{} has a name that is not valid Unicode", path.display())]
    NotUnicode { path: PathBuf },
    #[error("{} changed while it was sent", path.display())]
    Changed { path: PathBuf },
    #[error("there is nothing to send")]
    Nothing,
}

/// An entry and the local file or folder it comes from.
struct Source {
    entry: FileEntry,
    path: PathBuf,
}

/// The file whose data goes out.
struct Reading {
    file: File,
    offset: u64,
    hasher: Sha256,
}

pub(crate) struct Outgoing {
    pub(crate) number: u64,
    sources: Vec<Source>,
    /// The symbolic links inside folders that stay behind, as paths of the transfer.
    pub(crate) skipped: Vec<String>,
    total: u64,
    accepted: bool,
    /// The entry whose data goes out next.
    next_entry: usize,
    reading: Option<Reading>,
    sent: u64,
    pub(crate) acknowledged: u64,
}

impl Outgoing {
    /// Lists the files and folders at these paths, with the contents of the folders.
    pub(crate) fn new(number: u64, paths: &[PathBuf]) -> Result<Outgoing, SendError> {
        let mut listing = Listing { sources: Vec::new(), skipped: Vec::new() };
        let mut top_names = HashSet::new();
        for path in paths {
            let name = unique_name(path, &mut top_names)?;
            listing.add(path, name, true)?;
        }
        if listing.sources.is_empty() {
            return Err(SendError::Nothing);
        }
        let total = listing.sources.iter().map(|source| source.entry.size).sum();
        Ok(Outgoing {
            number,
            sources: listing.sources,
            skipped: listing.skipped,
            total,
            accepted: false,
            next_entry: 0,
            reading: None,
            sent: 0,
            acknowledged: 0,
        })
    }

    pub(crate) fn offer(&self) -> FileOffer {
        FileOffer {
            transfer: self.number,
            entries: self.sources.iter().map(|source| source.entry.clone()).collect(),
            total_size: self.total,
        }
    }

    /// The names of the items the user chose, as the receiver sees them.
    pub(crate) fn top_names(&self) -> Vec<String> {
        self.sources
            .iter()
            .filter(|source| !source.entry.path.contains('/'))
            .map(|source| source.entry.path.clone())
            .collect()
    }

    pub(crate) fn total(&self) -> u64 {
        self.total
    }

    pub(crate) fn accept(&mut self) {
        self.accepted = true;
    }

    /// Reads chunks while the receiver has acknowledged all but
    /// `SEND_WINDOW` bytes, and ends each file with its hash.
    pub(crate) fn fill(&mut self) -> Result<Vec<Body>, SendError> {
        let mut messages = Vec::new();
        while self.accepted && self.sent - self.acknowledged < SEND_WINDOW && self.next_entry < self.sources.len() {
            let index = self.next_entry;
            let source = &self.sources[index];
            if source.entry.directory {
                self.next_entry += 1;
                continue;
            }
            let reading = match &mut self.reading {
                Some(reading) => reading,
                None => {
                    let file = File::open(&source.path)
                        .map_err(|error| SendError::Read { path: source.path.clone(), source: error })?;
                    self.reading.insert(Reading { file, offset: 0, hasher: Sha256::new() })
                }
            };
            let left = source.entry.size - reading.offset;
            if left == 0 {
                let sha256 = std::mem::take(&mut reading.hasher).finalize().to_vec();
                messages.push(Body::EntryDone(FileEntryDone { transfer: self.number, entry: index as u32, sha256 }));
                self.reading = None;
                self.next_entry += 1;
                continue;
            }
            let mut data = vec![0; left.min(CHUNK_SIZE as u64) as usize];
            reading.file.read_exact(&mut data).map_err(|error| match error.kind() {
                io::ErrorKind::UnexpectedEof => SendError::Changed { path: source.path.clone() },
                _ => SendError::Read { path: source.path.clone(), source: error },
            })?;
            reading.hasher.update(&data);
            let length = data.len() as u64;
            messages.push(Body::Chunk(FileChunk {
                transfer: self.number,
                entry: index as u32,
                offset: reading.offset,
                data,
            }));
            reading.offset += length;
            self.sent += length;
        }
        Ok(messages)
    }
}

/// The entries of a transfer while the sender lists them.
struct Listing {
    sources: Vec<Source>,
    skipped: Vec<String>,
}

impl Listing {
    /// Adds an entry for the path, and for a folder its contents in name order.
    fn add(&mut self, path: &Path, relative: String, chosen: bool) -> Result<(), SendError> {
        let read_error = |error| SendError::Read { path: path.to_path_buf(), source: error };
        let metadata = if chosen { fs::metadata(path) } else { fs::symlink_metadata(path) }.map_err(read_error)?;
        if metadata.is_symlink() {
            self.skipped.push(relative);
            return Ok(());
        }
        let entry = FileEntry {
            path: relative.clone(),
            size: if metadata.is_dir() { 0 } else { metadata.len() },
            modified_ms: metadata.modified().map_or(0, milliseconds),
            directory: metadata.is_dir(),
        };
        self.sources.push(Source { entry, path: path.to_path_buf() });
        if metadata.is_dir() {
            let children =
                fs::read_dir(path).map_err(read_error)?.collect::<io::Result<Vec<_>>>().map_err(read_error)?;
            let mut children: Vec<PathBuf> = children.into_iter().map(|child| child.path()).collect();
            children.sort();
            let mut names = HashSet::new();
            for child in children {
                let name = unique_name(&child, &mut names)?;
                self.add(&child, format!("{relative}/{name}"), false)?;
            }
        }
        Ok(())
    }
}

/// The portable form of the path's name, numbered when a name in `taken`
/// matches it apart from case, and adds it to `taken`.
fn unique_name(path: &Path, taken: &mut HashSet<String>) -> Result<String, SendError> {
    let name = portable_name(&file_name(path)?);
    check_name(&name).map_err(|source| SendError::Name { path: path.to_path_buf(), source })?;
    let unique = (1..).map(|number| numbered_name(&name, number)).find(|name| !taken.contains(&name.to_lowercase()));
    let unique = unique.expect("some number is free");
    taken.insert(unique.to_lowercase());
    Ok(unique)
}

fn file_name(path: &Path) -> Result<String, SendError> {
    let name = path.file_name().unwrap_or(path.as_os_str());
    name.to_str().map(str::to_string).ok_or_else(|| SendError::NotUnicode { path: path.to_path_buf() })
}

fn milliseconds(time: SystemTime) -> i64 {
    time.duration_since(UNIX_EPOCH).map_or(0, |since| since.as_millis() as i64)
}
