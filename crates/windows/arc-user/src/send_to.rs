// SPDX-License-Identifier: MPL-2.0

//! The entry for the connected client in File Explorer's Send to menu,
//! design document 16. It is a shortcut to `arc-user send` with the
//! helper's process ID, and File Explorer adds the chosen files to its
//! arguments.

use std::path::{Path, PathBuf};

use anyhow::Context;
use arc_files::path::portable_name;
use windows::Win32::System::Com::{CLSCTX_INPROC_SERVER, CoCreateInstance, IPersistFile};
use windows::Win32::UI::Shell::{FOLDERID_SendTo, IShellLinkW, ShellLink};
use windows::core::{HSTRING, Interface};

use crate::known_folder;

/// Ends the file name of every entry a helper creates.
const ENTRY_SUFFIX: &str = " (DesktopArc).lnk";

pub struct SendTo {
    folder: PathBuf,
    /// The client the entry names, and the entry's path.
    entry: Option<(String, PathBuf)>,
}

impl SendTo {
    /// Removes entries that an earlier helper left behind when it ended
    /// without cleaning up.
    pub fn new() -> anyhow::Result<SendTo> {
        let folder = known_folder(&FOLDERID_SendTo).context("the Send to folder")?;
        for entry in std::fs::read_dir(&folder)?.flatten() {
            if entry.file_name().to_string_lossy().ends_with(ENTRY_SUFFIX) {
                remove(&entry.path());
            }
        }
        Ok(SendTo { folder, entry: None })
    }

    /// The client the entry names, while the menu shows one.
    pub fn client(&self) -> Option<&str> {
        self.entry.as_ref().map(|(client, _)| client.as_str())
    }

    /// Shows the entry for this client, or no entry.
    pub fn show(&mut self, client: Option<&str>) {
        if self.client() == client {
            return;
        }
        if let Some((_, path)) = self.entry.take() {
            remove(&path);
        }
        let Some(client) = client else {
            return;
        };
        match self.create(client) {
            Ok(path) => self.entry = Some((client.to_string(), path)),
            Err(error) => tracing::warn!("the Send to entry was not created: {error:#}"),
        }
    }

    fn create(&self, client: &str) -> anyhow::Result<PathBuf> {
        let path = self.folder.join(format!("{}{ENTRY_SUFFIX}", portable_name(client)));
        let executable = std::env::current_exe()?;
        unsafe {
            let link: IShellLinkW = CoCreateInstance(&ShellLink, None, CLSCTX_INPROC_SERVER)?;
            link.SetPath(&HSTRING::from(executable.as_path()))?;
            link.SetArguments(&HSTRING::from(format!("send --helper-pid {}", std::process::id())))?;
            link.SetDescription(&HSTRING::from(format!("Sends the files to {client} with DesktopArc")))?;
            link.cast::<IPersistFile>()?.Save(&HSTRING::from(path.as_path()), true)?;
        }
        tracing::info!(entry = %path.display(), "Send to entry created");
        Ok(path)
    }
}

fn remove(path: &Path) {
    if let Err(error) = std::fs::remove_file(path) {
        tracing::warn!(%error, entry = %path.display(), "a Send to entry was not removed");
    }
}
