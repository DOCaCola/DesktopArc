// SPDX-License-Identifier: MPL-2.0

//! The receiving side of a transfer. It writes each file to a partial file
//! next to its destination and renames it once the size and hash match.

use std::collections::{BTreeSet, HashMap};
use std::fs::{self, File, OpenOptions};
use std::io::{self, Write};
use std::path::{Path, PathBuf};
use std::time::{Duration, UNIX_EPOCH};

use arc_proto::v1::{FileChunk, FileEntry, FileEntryDone, FileOffer};
use sha2::{Digest, Sha256};

use crate::path::{PathError, check_path, numbered_name};

/// Ending of files that are still arriving.
const PARTIAL_SUFFIX: &str = ".desktoparc-partial";

/// Why a transfer cannot be received.
#[derive(Debug, thiserror::Error)]
pub enum ReceiveError {
    #[error(transparent)]
    Path(#[from] PathError),
    #[error("{} cannot be written: {source}", path.display())]
    Write { path: PathBuf, source: io::Error },
    #[error("the sender broke the order of the transfer")]
    OutOfOrder,
    #[error("{0} arrived damaged")]
    Damaged(String),
}

/// The file being written.
struct Writing {
    file: File,
    partial: PathBuf,
    offset: u64,
    hasher: Sha256,
}

pub(crate) struct Incoming {
    pub(crate) number: u64,
    entries: Vec<FileEntry>,
    /// Where each entry goes, with its first name made unique in the folder.
    destinations: Vec<PathBuf>,
    /// The items the sender chose, as they landed.
    top_paths: Vec<PathBuf>,
    total: u64,
    pub(crate) written: u64,
    /// The entry whose data arrives next.
    next_entry: usize,
    writing: Option<Writing>,
    /// Folders the transfer created, which a cancel removes again when they stay empty.
    created_folders: Vec<PathBuf>,
}

impl Incoming {
    /// Checks every path, picks unique names for the items in the folder,
    /// and creates the folders of the transfer. A transfer this side
    /// requested keeps its names and merges into the folder, replacing
    /// files of the same name, since the requester picked the folder for it.
    pub(crate) fn accept(offer: &FileOffer, folder: &Path) -> Result<Incoming, ReceiveError> {
        let requested = offer.request != 0;
        fs::create_dir_all(folder)
            .map_err(|error| ReceiveError::Write { path: folder.to_path_buf(), source: error })?;
        let mut renamed: HashMap<String, String> = HashMap::new();
        let mut top_paths = Vec::new();
        let mut destinations = Vec::new();
        for entry in &offer.entries {
            let names = check_path(&entry.path)?;
            let top = renamed.entry(names[0].to_string()).or_insert_with(|| {
                let unique = match requested {
                    true => names[0].to_string(),
                    false => (1..)
                        .map(|number| numbered_name(names[0], number))
                        .find(|name| is_free(folder, name))
                        .expect("some number is free"),
                };
                top_paths.push(folder.join(&unique));
                unique
            });
            let mut destination = folder.join(top.as_str());
            destination.extend(&names[1..]);
            destinations.push(destination);
        }

        let mut folders = BTreeSet::new();
        for (entry, destination) in offer.entries.iter().zip(&destinations) {
            let mut path =
                if entry.directory { destination.as_path() } else { destination.parent().expect("inside the folder") };
            while path != folder {
                folders.insert(path.to_path_buf());
                path = path.parent().expect("inside the folder");
            }
        }
        let mut created_folders = Vec::new();
        for path in folders {
            match fs::create_dir(&path) {
                Ok(()) => created_folders.push(path),
                Err(error) if error.kind() == io::ErrorKind::AlreadyExists => {}
                Err(error) => {
                    remove_empty(&created_folders);
                    return Err(ReceiveError::Write { path, source: error });
                }
            }
        }

        let mut incoming = Incoming {
            number: offer.transfer,
            entries: offer.entries.clone(),
            destinations,
            top_paths,
            total: offer.total_size,
            written: 0,
            next_entry: 0,
            writing: None,
            created_folders,
        };
        incoming.skip_folders();
        Ok(incoming)
    }

    pub(crate) fn total(&self) -> u64 {
        self.total
    }

    pub(crate) fn top_paths(&self) -> &[PathBuf] {
        &self.top_paths
    }

    pub(crate) fn top_names(&self) -> Vec<String> {
        let name = |path: &PathBuf| path.file_name().expect("named").to_string_lossy().into_owned();
        self.top_paths.iter().map(name).collect()
    }

    pub(crate) fn is_complete(&self) -> bool {
        self.next_entry == self.entries.len()
    }

    /// Writes a chunk, which has to continue the current file.
    pub(crate) fn chunk(&mut self, chunk: &FileChunk) -> Result<(), ReceiveError> {
        if chunk.entry as usize != self.next_entry
            || chunk.offset + chunk.data.len() as u64 > self.entries[self.next_entry].size
        {
            return Err(ReceiveError::OutOfOrder);
        }
        let writing = self.writing()?;
        if chunk.offset != writing.offset {
            return Err(ReceiveError::OutOfOrder);
        }
        writing
            .file
            .write_all(&chunk.data)
            .map_err(|error| ReceiveError::Write { path: writing.partial.clone(), source: error })?;
        writing.hasher.update(&chunk.data);
        writing.offset += chunk.data.len() as u64;
        self.written += chunk.data.len() as u64;
        Ok(())
    }

    /// Checks the finished file and gives it its name.
    pub(crate) fn entry_done(&mut self, done: &FileEntryDone) -> Result<(), ReceiveError> {
        if done.entry as usize != self.next_entry {
            return Err(ReceiveError::OutOfOrder);
        }
        let entry = &self.entries[self.next_entry];
        let destination = self.destinations[self.next_entry].clone();
        let modified_ms = entry.modified_ms;
        let size = entry.size;
        let name = entry.path.clone();
        let writing = self.writing()?;
        if writing.offset != size || writing.hasher.clone().finalize()[..] != done.sha256[..] {
            return Err(ReceiveError::Damaged(name));
        }
        let writing = self.writing.take().expect("written above");
        let write_error = |error| ReceiveError::Write { path: destination.clone(), source: error };
        if modified_ms > 0 {
            let modified = UNIX_EPOCH + Duration::from_millis(modified_ms as u64);
            writing.file.set_modified(modified).map_err(write_error)?;
        }
        drop(writing.file);
        fs::rename(&writing.partial, &destination).map_err(write_error)?;
        self.next_entry += 1;
        self.skip_folders();
        Ok(())
    }

    /// Deletes the file that was still arriving and the folders that stayed empty.
    pub(crate) fn discard(&mut self) {
        if let Some(writing) = self.writing.take() {
            drop(writing.file);
            if let Err(error) = fs::remove_file(&writing.partial) {
                tracing::warn!(path = %writing.partial.display(), %error, "partial file not removed");
            }
        }
        remove_empty(&self.created_folders);
    }

    /// The current file, opened on its first chunk.
    fn writing(&mut self) -> Result<&mut Writing, ReceiveError> {
        if self.writing.is_none() {
            let destination = &self.destinations[self.next_entry];
            let mut partial = destination.clone().into_os_string();
            partial.push(PARTIAL_SUFFIX);
            let partial = PathBuf::from(partial);
            let file = OpenOptions::new()
                .write(true)
                .create(true)
                .truncate(true)
                .open(&partial)
                .map_err(|error| ReceiveError::Write { path: partial.clone(), source: error })?;
            self.writing = Some(Writing { file, partial, offset: 0, hasher: Sha256::new() });
        }
        Ok(self.writing.as_mut().expect("opened above"))
    }

    fn skip_folders(&mut self) {
        while self.entries.get(self.next_entry).is_some_and(|entry| entry.directory) {
            self.next_entry += 1;
        }
    }
}

/// Whether neither the name nor its partial file exists in the folder.
fn is_free(folder: &Path, name: &str) -> bool {
    let partial = format!("{name}{PARTIAL_SUFFIX}");
    !folder.join(name).exists() && !folder.join(partial).exists()
}

/// Removes the folders that are empty, deepest first. Folders with files stay.
fn remove_empty(folders: &[PathBuf]) {
    for folder in folders.iter().rev() {
        let _ = fs::remove_dir(folder);
    }
}
