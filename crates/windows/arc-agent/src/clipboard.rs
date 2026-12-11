// SPDX-License-Identifier: MPL-2.0

//! Clipboard sharing on the host, design document 12.
//!
//! Host copies become offers to the client. Client offers become delayed
//! formats on the host's clipboard, whose data arrives in the background and
//! completes a waiting paste through `WM_RENDERFORMAT`.
//!
//! Copied files reach the client as a file list, design document 16. The
//! agent runs as SYSTEM and does not see the formats File Explorer puts on
//! the clipboard, so the arc-user helper reads the paths and lists the
//! files. The list comes back here and joins the copy's offer.
//!
//! The client's copied files take the other way. The agent fetches the
//! client's file list right after the offer and passes it on, and the
//! helper puts the files on the clipboard as virtual files for the user's
//! apps. The files' names stay as text until then.

use std::collections::{HashMap, VecDeque};
use std::path::Path;
use std::sync::Arc;
use std::time::{Duration, Instant};

use arc_clipboard::{
    ClipboardSettings, ClipboardSync, DEFAULT_MAX_FORMAT_BYTES, LocalContent, MIME_FILE_LIST, MIME_HTML, MIME_PNG,
    MIME_RTF, MIME_TEXT, SyncAction, html, text,
};
use arc_proto::v1::ClipboardFileList;
use arc_proto::v1::agent_event::Body as Event;
use arc_proto::v1::clipboard_message::Body as ClipboardBody;
use crossbeam_channel::{Receiver, RecvTimeoutError};
use windows::Win32::Foundation::{CloseHandle, GlobalFree};
use windows::Win32::Foundation::{HANDLE, HGLOBAL, HWND, LPARAM, WPARAM};
use windows::Win32::System::DataExchange::{
    CloseClipboard, EmptyClipboard, GetClipboardData, GetClipboardOwner, GetClipboardSequenceNumber,
    GetOpenClipboardWindow, IsClipboardFormatAvailable, OpenClipboard, RegisterClipboardFormatW, SetClipboardData,
};
use windows::Win32::System::Memory::{GMEM_MOVEABLE, GlobalAlloc, GlobalLock, GlobalSize, GlobalUnlock};
use windows::Win32::System::Threading::{
    OpenProcess, PROCESS_NAME_WIN32, PROCESS_QUERY_LIMITED_INFORMATION, QueryFullProcessImageNameW,
};
use windows::Win32::UI::WindowsAndMessaging::{GetWindowThreadProcessId, PostMessageW};
use windows::core::{PWSTR, w};

use crate::Shared;
use crate::image;
use crate::window::{WM_COMMANDS, WindowCommand};

const CF_DIB: u32 = 8;
const CF_UNICODETEXT: u32 = 13;
const CF_DIBV5: u32 = 17;

/// How long a paste waits for the client's data.
const RENDER_TIMEOUT: Duration = Duration::from_secs(10);
const OPEN_ATTEMPTS: u32 = 10;
const OPEN_RETRY_DELAY: Duration = Duration::from_millis(10);

/// Registered clipboard formats.
struct Formats {
    html: u32,
    rtf: u32,
    png: u32,
    /// Markers that password managers set on copied secrets.
    exclude_from_monitoring: u32,
    history: u32,
    cloud: u32,
}

impl Formats {
    fn register() -> Formats {
        unsafe {
            Formats {
                html: RegisterClipboardFormatW(w!("HTML Format")),
                rtf: RegisterClipboardFormatW(w!("Rich Text Format")),
                png: RegisterClipboardFormatW(w!("PNG")),
                exclude_from_monitoring: RegisterClipboardFormatW(w!("ExcludeClipboardContentFromMonitorProcessing")),
                history: RegisterClipboardFormatW(w!("CanIncludeInClipboardHistory")),
                cloud: RegisterClipboardFormatW(w!("CanUploadToCloudClipboard")),
            }
        }
    }
}

/// Client formats placed on the host's clipboard as delayed formats.
struct Placed {
    sequence: u64,
    mimes: Vec<String>,
    received: HashMap<String, Vec<u8>>,
    cancelled: bool,
}

pub struct Clipboard {
    shared: Arc<Shared>,
    hwnd: HWND,
    commands: Receiver<WindowCommand>,
    /// Commands that arrived while a paste waited for data.
    deferred: VecDeque<WindowCommand>,
    sync: ClipboardSync,
    secure_desktop: bool,
    formats: Formats,
    placed: Option<Placed>,
}

impl Clipboard {
    pub fn new(shared: Arc<Shared>, hwnd: HWND, commands: Receiver<WindowCommand>) -> Clipboard {
        // Sharing stays off until the service sends the session's settings.
        let settings = ClipboardSettings {
            send: false,
            receive: false,
            max_format_bytes: DEFAULT_MAX_FORMAT_BYTES,
            sync_sensitive: false,
        };
        Clipboard {
            shared,
            hwnd,
            commands,
            deferred: VecDeque::new(),
            sync: ClipboardSync::new(settings),
            secure_desktop: false,
            formats: Formats::register(),
            placed: None,
        }
    }

    pub fn drain_commands(&mut self) {
        while let Some(command) = self.deferred.pop_front() {
            self.command(command);
        }
        while let Ok(command) = self.commands.try_recv() {
            self.command(command);
        }
    }

    fn command(&mut self, command: WindowCommand) {
        match command {
            WindowCommand::Settings(settings) => self.sync.set_settings(ClipboardSettings {
                send: settings.to_client,
                receive: settings.from_client,
                max_format_bytes: if settings.max_format_bytes == 0 {
                    DEFAULT_MAX_FORMAT_BYTES
                } else {
                    settings.max_format_bytes
                },
                sync_sensitive: settings.sync_sensitive,
            }),
            WindowCommand::Remote(message) => {
                if self.secure_desktop {
                    return;
                }
                for action in self.sync.handle_remote(message) {
                    self.apply(action);
                }
            }
            WindowCommand::Desktop { secure } => self.secure_desktop = secure,
            WindowCommand::FileList(list) => self.offer_files(list),
        }
    }

    fn apply(&mut self, action: SyncAction) {
        match action {
            SyncAction::Send(message) => self.shared.events.send(Event::Clipboard(message)),
            SyncAction::PlaceDelayed { sequence, mimes, sensitive } => {
                let files = mimes.iter().any(|mime| mime == MIME_FILE_LIST);
                self.place(sequence, mimes, sensitive);
                // The helper needs the list to offer the files, even for an on-demand offer.
                if files {
                    for action in self.sync.format_needed(sequence, MIME_FILE_LIST) {
                        self.apply(action);
                    }
                }
            }
            SyncAction::FormatReady { sequence, mime, data } if mime == MIME_FILE_LIST => {
                tracing::info!(sequence, "the client copied files");
                self.shared.events.send(Event::ClientFileList(data));
            }
            SyncAction::FormatReady { sequence, mime, data } => {
                if let Some(placed) = self.placed.as_mut().filter(|placed| placed.sequence == sequence) {
                    placed.received.insert(mime, data);
                }
            }
            SyncAction::TransferCancelled { sequence } => {
                if let Some(placed) = self.placed.as_mut().filter(|placed| placed.sequence == sequence) {
                    placed.cancelled = true;
                }
            }
            SyncAction::ReadLocal { .. } => unreachable!("the agent reads its clipboard before it offers it"),
        }
    }

    /// A copy on the host. Changes the agent made itself are skipped, so
    /// client content never echoes back.
    pub fn local_changed(&mut self) {
        if self.secure_desktop {
            return;
        }
        if unsafe { GetClipboardOwner() }.is_ok_and(|owner| owner == self.hwnd) {
            return;
        }
        let Some(content) = self.read_local() else {
            return;
        };
        for action in self.sync.local_changed(content) {
            self.apply(action);
        }
    }

    /// The helper listed the files of a host copy. The copy is offered again
    /// with the list while the clipboard still holds it, and with the files'
    /// names as its text unless it has text.
    fn offer_files(&mut self, list: ClipboardFileList) {
        if self.secure_desktop || unsafe { GetClipboardSequenceNumber() } as u64 != list.copy {
            return;
        }
        let Some(mut content) = self.read_local() else {
            return;
        };
        if !content.formats.iter().any(|(mime, _)| mime == MIME_TEXT) {
            content.formats.push((MIME_TEXT.to_string(), text::to_wire(&list.names).into_bytes()));
        }
        content.formats.push((MIME_FILE_LIST.to_string(), list.list));
        for action in self.sync.local_changed(content) {
            self.apply(action);
        }
    }

    fn read_local(&self) -> Option<LocalContent> {
        if !self.open() {
            tracing::warn!("clipboard stayed busy, the copy is not shared");
            return None;
        }
        let mut formats = Vec::new();
        if let Some(bytes) = self.read_format(CF_UNICODETEXT) {
            let units: Vec<u16> = bytes
                .chunks_exact(2)
                .map(|pair| u16::from_le_bytes([pair[0], pair[1]]))
                .take_while(|&unit| unit != 0)
                .collect();
            formats.push((MIME_TEXT.to_string(), text::to_wire(&String::from_utf16_lossy(&units)).into_bytes()));
        }
        if let Some(fragment) = self.read_format(self.formats.html).and_then(|bytes| html::from_cf_html(&bytes)) {
            formats.push((MIME_HTML.to_string(), fragment.into_bytes()));
        }
        if let Some(mut rtf) = self.read_format(self.formats.rtf) {
            while rtf.last() == Some(&0) {
                rtf.pop();
            }
            formats.push((MIME_RTF.to_string(), rtf));
        }
        let png = self.read_format(self.formats.png).or_else(|| {
            self.read_format(CF_DIBV5).or_else(|| self.read_format(CF_DIB)).and_then(|dib| image::dib_to_png(&dib))
        });
        if let Some(png) = png {
            formats.push((MIME_PNG.to_string(), png));
        }
        let sensitive = self.available(self.formats.exclude_from_monitoring)
            || self.marker_is_zero(self.formats.history)
            || self.marker_is_zero(self.formats.cloud);
        unsafe {
            let _ = CloseClipboard();
        }
        Some(LocalContent { formats, sensitive })
    }

    /// Places the client's formats as delayed formats. The client's data
    /// follows in the background, and a paste before it arrives waits.
    fn place(&mut self, sequence: u64, mimes: Vec<String>, sensitive: bool) {
        if !self.open() {
            tracing::warn!("clipboard stayed busy, the client's copy is not placed");
            return;
        }
        unsafe {
            let _ = EmptyClipboard();
        }
        for mime in &mimes {
            for format in self.native_formats(mime) {
                // A null handle asks for the data later through WM_RENDERFORMAT.
                unsafe {
                    let _ = SetClipboardData(format, None);
                }
            }
        }
        if sensitive {
            // The host's clipboard history, cloud clipboard, and clipboard
            // managers leave the secret alone, as on the client.
            self.set_data(self.formats.exclude_from_monitoring, &[0]);
            self.set_data(self.formats.history, &0u32.to_le_bytes());
            self.set_data(self.formats.cloud, &0u32.to_le_bytes());
        }
        unsafe {
            let _ = CloseClipboard();
        }
        self.placed = Some(Placed { sequence, mimes, received: HashMap::new(), cancelled: false });
    }

    /// An app pastes a delayed format. The clipboard is already open for the
    /// requesting app, so the data goes in without opening it. Formats of an
    /// on-demand offer are requested now, and the client reads them then.
    pub fn render(&mut self, format: u32) {
        let Some(mime) = self.mime_for(format) else {
            return;
        };
        let Some(sequence) = self.placed.as_ref().map(|placed| placed.sequence) else {
            return;
        };
        tracing::info!(mime, app = requesting_app(), "an app asked for delayed clipboard data");
        for action in self.sync.format_needed(sequence, mime) {
            self.apply(action);
        }
        match self.wait_for(mime) {
            Some(data) => match self.native_bytes(format, &data) {
                Some(bytes) => self.set_data(format, &bytes),
                None => tracing::warn!(format, "clipboard data did not convert"),
            },
            None => tracing::warn!(mime, "clipboard data did not arrive in time"),
        }
        if !self.deferred.is_empty() {
            unsafe {
                let _ = PostMessageW(Some(self.hwnd), WM_COMMANDS, WPARAM(0), LPARAM(0));
            }
        }
    }

    /// The agent exits while it owns delayed formats, so every format gets its data now.
    pub fn render_all(&mut self) {
        if !self.open() {
            return;
        }
        let owned = unsafe { GetClipboardOwner() }.is_ok_and(|owner| owner == self.hwnd);
        let mimes = self.placed.as_ref().map(|placed| placed.mimes.clone()).unwrap_or_default();
        if owned {
            for mime in &mimes {
                for format in self.native_formats(mime) {
                    self.render(format);
                }
            }
        }
        unsafe {
            let _ = CloseClipboard();
        }
    }

    /// Another app replaced the clipboard content the agent placed.
    pub fn replaced(&mut self) {
        self.placed = None;
    }

    /// Waits until the client's data for `mime` arrives. Only chunks and
    /// cancels are handled meanwhile, because a new offer would need the
    /// clipboard that the pasting app holds open.
    fn wait_for(&mut self, mime: &str) -> Option<Vec<u8>> {
        let deadline = Instant::now() + RENDER_TIMEOUT;
        loop {
            let placed = self.placed.as_ref()?;
            if let Some(data) = placed.received.get(mime) {
                return Some(data.clone());
            }
            if placed.cancelled {
                return None;
            }
            let remaining = deadline.saturating_duration_since(Instant::now());
            match self.commands.recv_timeout(remaining) {
                Ok(WindowCommand::Remote(message))
                    if matches!(message.body, Some(ClipboardBody::Chunk(_) | ClipboardBody::Cancel(_))) =>
                {
                    self.command(WindowCommand::Remote(message));
                }
                Ok(other) => self.deferred.push_back(other),
                Err(RecvTimeoutError::Timeout | RecvTimeoutError::Disconnected) => return None,
            }
        }
    }

    fn native_formats(&self, mime: &str) -> Vec<u32> {
        match mime {
            MIME_TEXT => vec![CF_UNICODETEXT],
            MIME_HTML => vec![self.formats.html],
            MIME_RTF => vec![self.formats.rtf],
            // Windows derives CF_DIB and CF_BITMAP from CF_DIBV5 for older apps.
            MIME_PNG => vec![self.formats.png, CF_DIBV5],
            _ => Vec::new(),
        }
    }

    fn mime_for(&self, format: u32) -> Option<&'static str> {
        match format {
            CF_UNICODETEXT => Some(MIME_TEXT),
            CF_DIBV5 => Some(MIME_PNG),
            format if format == self.formats.html => Some(MIME_HTML),
            format if format == self.formats.rtf => Some(MIME_RTF),
            format if format == self.formats.png => Some(MIME_PNG),
            _ => None,
        }
    }

    fn native_bytes(&self, format: u32, data: &[u8]) -> Option<Vec<u8>> {
        match format {
            CF_UNICODETEXT => {
                let text = text::to_crlf(&String::from_utf8_lossy(data));
                Some(text.encode_utf16().chain(std::iter::once(0)).flat_map(u16::to_le_bytes).collect())
            }
            CF_DIBV5 => image::png_to_dibv5(data),
            format if format == self.formats.html => Some(html::to_cf_html(&String::from_utf8_lossy(data))),
            _ => Some(data.to_vec()),
        }
    }

    /// Opens the clipboard, which another app may hold for a moment.
    fn open(&self) -> bool {
        for _ in 0..OPEN_ATTEMPTS {
            if unsafe { OpenClipboard(Some(self.hwnd)) }.is_ok() {
                return true;
            }
            std::thread::sleep(OPEN_RETRY_DELAY);
        }
        false
    }

    fn available(&self, format: u32) -> bool {
        unsafe { IsClipboardFormatAvailable(format) }.is_ok()
    }

    /// The history and cloud markers hold a DWORD, and 0 excludes the content.
    fn marker_is_zero(&self, format: u32) -> bool {
        self.read_format(format).is_some_and(|bytes| bytes.len() >= 4 && bytes[..4] == [0, 0, 0, 0])
    }

    /// Reads one format from the open clipboard.
    fn read_format(&self, format: u32) -> Option<Vec<u8>> {
        if !self.available(format) {
            return None;
        }
        let handle = unsafe { GetClipboardData(format) }.ok()?;
        let memory = HGLOBAL(handle.0);
        unsafe {
            let size = GlobalSize(memory);
            let pointer = GlobalLock(memory) as *const u8;
            if pointer.is_null() {
                return None;
            }
            let bytes = std::slice::from_raw_parts(pointer, size).to_vec();
            let _ = GlobalUnlock(memory);
            Some(bytes)
        }
    }

    /// Puts data on the open clipboard. The clipboard owns the memory once
    /// SetClipboardData succeeds.
    fn set_data(&self, format: u32, bytes: &[u8]) {
        unsafe {
            let Ok(memory) = GlobalAlloc(GMEM_MOVEABLE, bytes.len().max(1)) else {
                tracing::warn!(format, "clipboard memory allocation failed");
                return;
            };
            let pointer = GlobalLock(memory) as *mut u8;
            if pointer.is_null() {
                let _ = GlobalFree(Some(memory));
                return;
            }
            std::ptr::copy_nonoverlapping(bytes.as_ptr(), pointer, bytes.len());
            let _ = GlobalUnlock(memory);
            if let Err(error) = SetClipboardData(format, Some(HANDLE(memory.0))) {
                tracing::warn!(%error, format, "SetClipboardData failed");
                let _ = GlobalFree(Some(memory));
            }
        }
    }
}

/// The executable name of the app that holds the clipboard open. During
/// `WM_RENDERFORMAT` that is the app that asked for the delayed format.
fn requesting_app() -> String {
    let Ok(window) = (unsafe { GetOpenClipboardWindow() }) else {
        return "an app that opened the clipboard without a window".into();
    };
    let mut process_id = 0;
    unsafe { GetWindowThreadProcessId(window, Some(&mut process_id)) };
    let unknown = format!("process {process_id}");
    let Ok(process) = (unsafe { OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, false, process_id) }) else {
        return unknown;
    };
    let mut path = [0u16; 1024];
    let mut length = path.len() as u32;
    let queried =
        unsafe { QueryFullProcessImageNameW(process, PROCESS_NAME_WIN32, PWSTR(path.as_mut_ptr()), &mut length) };
    unsafe {
        let _ = CloseHandle(process);
    }
    match queried {
        Ok(()) => {
            let path = String::from_utf16_lossy(&path[..length as usize]);
            Path::new(&path).file_name().map_or(unknown, |name| name.to_string_lossy().into_owned())
        }
        Err(_) => unknown,
    }
}
