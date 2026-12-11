// SPDX-License-Identifier: MPL-2.0

//! Files the client copied, pasted on the host, design document 16.
//!
//! The helper puts an OLE data object with virtual files on the clipboard.
//! `FileGroupDescriptorW` lists the files and folders, and `FileContents`
//! gives the content of one file as a stream. An app that pastes, such as
//! File Explorer, asks for each file's content in turn. The helper then
//! requests that entry from the client, waits until it arrived in the
//! list's folder, and returns a stream on the received file.
//!
//! The data object lives on its own thread, which pumps the messages OLE
//! needs. It offers no text, so the agent finds nothing on the clipboard
//! to offer back to the client.

use std::cell::RefCell;
use std::collections::HashSet;
use std::mem::ManuallyDrop;
use std::path::PathBuf;
use std::time::Duration;

use arc_proto::v1::FileList;
use crossbeam_channel::{Receiver, Sender};
use windows::Win32::Foundation::{
    DV_E_FORMATETC, DV_E_LINDEX, E_FAIL, E_NOTIMPL, FILETIME, GlobalFree, LPARAM, OLE_E_ADVISENOTSUPPORTED, S_OK,
    WPARAM,
};
use windows::Win32::Storage::FileSystem::{FILE_ATTRIBUTE_DIRECTORY, FILE_ATTRIBUTE_NORMAL};
use windows::Win32::System::Com::{
    DATADIR_GET, DVASPECT_CONTENT, FORMATETC, IAdviseSink, IDataObject, IDataObject_Impl, IEnumFORMATETC,
    IEnumSTATDATA, IStream, STGM_READ, STGM_SHARE_DENY_WRITE, STGMEDIUM, STGMEDIUM_0, TYMED, TYMED_HGLOBAL,
    TYMED_ISTREAM,
};
use windows::Win32::System::DataExchange::{GetClipboardSequenceNumber, RegisterClipboardFormatW};
use windows::Win32::System::Memory::{GMEM_MOVEABLE, GlobalAlloc, GlobalLock, GlobalUnlock};
use windows::Win32::System::Ole::{DROPEFFECT_COPY, OleInitialize, OleSetClipboard, OleUninitialize};
use windows::Win32::System::Threading::GetCurrentThreadId;
use windows::Win32::UI::Shell::{
    CFSTR_FILECONTENTS, CFSTR_FILEDESCRIPTORW, CFSTR_PREFERREDDROPEFFECT, FD_ATTRIBUTES, FD_FILESIZE, FD_PROGRESSUI,
    FD_UNICODE, FD_WRITESTIME, FILEDESCRIPTORW, SHCreateStdEnumFmtEtc, SHCreateStreamOnFileEx,
};
use windows::Win32::UI::WindowsAndMessaging::{
    DispatchMessageW, GetMessageW, MSG, PM_NOREMOVE, PeekMessageW, PostThreadMessageW, WM_APP,
};
use windows::core::{BOOL, HRESULT, HSTRING, Ref, implement};

/// Wakes the paste thread for its commands.
const WM_COMMANDS: u32 = WM_APP + 1;

/// How long the helper waits at its exit for the files to leave the clipboard.
const STOP_TIMEOUT: Duration = Duration::from_secs(2);

/// A `FILEDESCRIPTORW` name holds at most this many UTF-16 units before its terminating zero.
const MAX_NAME_UNITS: usize = 259;

/// Milliseconds from 1601, where file times start, to the Unix epoch.
const UNIX_EPOCH_IN_FILETIME_MS: i64 = 11_644_473_600_000;

/// A file's content that a pasting app asked for.
pub struct EntryRequest {
    pub list: u64,
    pub entry: u32,
    pub folder: PathBuf,
    /// Why the file did not arrive, or nothing once it is in the folder.
    pub reply: Sender<Result<(), String>>,
}

enum Command {
    Place { list: FileList, folder: PathBuf },
    Clear,
    Stop { done: Sender<()> },
}

/// The paste thread.
pub struct Paste {
    commands: Sender<Command>,
    thread: u32,
}

impl Paste {
    /// Puts the client's files on the clipboard, which replaces its content.
    pub fn place(&self, list: FileList, folder: PathBuf) {
        self.send(Command::Place { list, folder });
    }

    /// Takes the client's files off the clipboard if they are still there.
    pub fn clear(&self) {
        self.send(Command::Clear);
    }

    /// Takes the files off the clipboard and ends the thread. Otherwise
    /// Windows would ask the data object for every format as the helper
    /// exits, and keep the list without the files.
    pub fn stop(&self) {
        let (done, stopped) = crossbeam_channel::bounded(1);
        self.send(Command::Stop { done });
        if stopped.recv_timeout(STOP_TIMEOUT).is_err() {
            tracing::warn!("the client's files may still be on the clipboard");
        }
    }

    fn send(&self, command: Command) {
        let _ = self.commands.send(command);
        unsafe {
            let _ = PostThreadMessageW(self.thread, WM_COMMANDS, WPARAM(0), LPARAM(0));
        }
    }
}

/// Starts the paste thread. Requests for files go to `requests`.
pub fn start(requests: Sender<EntryRequest>) -> anyhow::Result<Paste> {
    let (commands, receiver) = crossbeam_channel::unbounded();
    let (ready_sender, ready) = crossbeam_channel::bounded(1);
    std::thread::Builder::new().name("paste".into()).spawn(move || run(receiver, requests, ready_sender))?;
    let thread = ready.recv()??;
    Ok(Paste { commands, thread })
}

fn run(commands: Receiver<Command>, requests: Sender<EntryRequest>, ready: Sender<windows::core::Result<u32>>) {
    if let Err(error) = unsafe { OleInitialize(None) } {
        let _ = ready.send(Err(error));
        return;
    }
    let mut message = MSG::default();
    // Creates the thread's message queue, so posted commands find it.
    unsafe {
        let _ = PeekMessageW(&mut message, None, 0, 0, PM_NOREMOVE);
    }
    let formats = Formats::register();
    let _ = ready.send(Ok(unsafe { GetCurrentThreadId() }));
    // The clipboard sequence number after the helper placed files.
    let mut placed: Option<u32> = None;
    while unsafe { GetMessageW(&mut message, None, 0, 0) }.0 > 0 {
        if message.hwnd.is_invalid() && message.message == WM_COMMANDS {
            for command in commands.try_iter() {
                match command {
                    Command::Place { list, folder } => {
                        let object: IDataObject = VirtualFiles::new(list, folder, formats, requests.clone()).into();
                        match unsafe { OleSetClipboard(&object) } {
                            Ok(()) => placed = Some(unsafe { GetClipboardSequenceNumber() }),
                            Err(error) => tracing::warn!(%error, "the client's files cannot go on the clipboard"),
                        }
                    }
                    Command::Clear => clear(&mut placed),
                    Command::Stop { done } => {
                        clear(&mut placed);
                        unsafe { OleUninitialize() };
                        let _ = done.send(());
                        return;
                    }
                }
            }
            continue;
        }
        unsafe { DispatchMessageW(&message) };
    }
}

/// Empties the clipboard while it still holds the files the helper placed.
fn clear(placed: &mut Option<u32>) {
    if placed.take() == Some(unsafe { GetClipboardSequenceNumber() }) {
        unsafe {
            let _ = OleSetClipboard(None::<&IDataObject>);
        }
    }
}

/// The clipboard formats of virtual files.
#[derive(Clone, Copy)]
struct Formats {
    descriptor: u16,
    contents: u16,
    drop_effect: u16,
}

impl Formats {
    fn register() -> Formats {
        unsafe {
            Formats {
                descriptor: RegisterClipboardFormatW(CFSTR_FILEDESCRIPTORW) as u16,
                contents: RegisterClipboardFormatW(CFSTR_FILECONTENTS) as u16,
                drop_effect: RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT) as u16,
            }
        }
    }

    fn all(&self) -> [FORMATETC; 3] {
        [
            format_etc(self.descriptor, TYMED_HGLOBAL),
            format_etc(self.contents, TYMED_ISTREAM),
            format_etc(self.drop_effect, TYMED_HGLOBAL),
        ]
    }
}

fn format_etc(format: u16, tymed: TYMED) -> FORMATETC {
    FORMATETC {
        cfFormat: format,
        ptd: std::ptr::null_mut(),
        dwAspect: DVASPECT_CONTENT.0,
        lindex: -1,
        tymed: tymed.0 as u32,
    }
}

#[implement(IDataObject)]
struct VirtualFiles {
    list: FileList,
    /// List entries in the order of the descriptor. `FileContents` names a
    /// file by its position there.
    entries: Vec<u32>,
    folder: PathBuf,
    formats: Formats,
    requests: Sender<EntryRequest>,
    /// Entries that already arrived in the folder.
    received: RefCell<HashSet<u32>>,
}

impl VirtualFiles {
    /// Entries whose paths are too long for a file descriptor stay out.
    fn new(list: FileList, folder: PathBuf, formats: Formats, requests: Sender<EntryRequest>) -> VirtualFiles {
        let entries: Vec<u32> = (0..list.entries.len() as u32)
            .filter(|&index| windows_path(&list.entries[index as usize].path).encode_utf16().count() <= MAX_NAME_UNITS)
            .collect();
        let left_out = list.entries.len() - entries.len();
        if left_out > 0 {
            tracing::warn!(left_out, "copied files with paths too long to paste are left out");
        }
        tracing::info!(list = list.list, entries = entries.len(), "the client's files are on the clipboard");
        VirtualFiles { list, entries, folder, formats, requests, received: RefCell::new(HashSet::new()) }
    }

    fn supports(&self, format: &FORMATETC) -> bool {
        self.formats.all().iter().any(|offered| {
            offered.cfFormat == format.cfFormat
                && format.dwAspect == DVASPECT_CONTENT.0
                && format.tymed & offered.tymed != 0
        })
    }

    /// `FILEGROUPDESCRIPTORW`, a count followed by one descriptor per entry.
    fn descriptor(&self) -> Vec<u8> {
        let mut bytes = (self.entries.len() as u32).to_le_bytes().to_vec();
        for &index in &self.entries {
            let entry = &self.list.entries[index as usize];
            let mut descriptor = FILEDESCRIPTORW {
                dwFlags: (FD_ATTRIBUTES.0 | FD_PROGRESSUI.0 | FD_UNICODE.0) as u32,
                dwFileAttributes: FILE_ATTRIBUTE_NORMAL.0,
                ..Default::default()
            };
            if entry.directory {
                descriptor.dwFileAttributes = FILE_ATTRIBUTE_DIRECTORY.0;
            } else {
                descriptor.dwFlags |= FD_FILESIZE.0 as u32;
                descriptor.nFileSizeHigh = (entry.size >> 32) as u32;
                descriptor.nFileSizeLow = entry.size as u32;
            }
            if entry.modified_ms > 0 {
                descriptor.dwFlags |= FD_WRITESTIME.0 as u32;
                let time = ((entry.modified_ms + UNIX_EPOCH_IN_FILETIME_MS) * 10_000) as u64;
                descriptor.ftLastWriteTime =
                    FILETIME { dwLowDateTime: time as u32, dwHighDateTime: (time >> 32) as u32 };
            }
            // The descriptor is packed, so its name is assigned as a whole.
            let mut name = [0u16; MAX_NAME_UNITS + 1];
            for (slot, unit) in name.iter_mut().zip(windows_path(&entry.path).encode_utf16()) {
                *slot = unit;
            }
            descriptor.cFileName = name;
            let raw = &descriptor as *const FILEDESCRIPTORW as *const u8;
            bytes.extend_from_slice(unsafe { std::slice::from_raw_parts(raw, size_of::<FILEDESCRIPTORW>()) });
        }
        bytes
    }

    /// A stream on one file, which the client sends when it is first asked for.
    fn contents(&self, position: i32) -> windows::core::Result<STGMEDIUM> {
        let index = usize::try_from(position)
            .ok()
            .and_then(|position| self.entries.get(position).copied())
            .filter(|&index| !self.list.entries[index as usize].directory)
            .ok_or(windows::core::Error::from(DV_E_LINDEX))?;
        if !self.received.borrow().contains(&index) {
            self.fetch(index)?;
            self.received.borrow_mut().insert(index);
        }
        let path = self.folder.join(windows_path(&self.list.entries[index as usize].path));
        let stream = unsafe {
            SHCreateStreamOnFileEx(
                &HSTRING::from(path.as_path()),
                STGM_READ.0 | STGM_SHARE_DENY_WRITE.0,
                FILE_ATTRIBUTE_NORMAL.0,
                false,
                None::<&IStream>,
            )?
        };
        Ok(STGMEDIUM {
            tymed: TYMED_ISTREAM.0 as u32,
            u: STGMEDIUM_0 { pstm: ManuallyDrop::new(Some(stream)) },
            pUnkForRelease: ManuallyDrop::new(None),
        })
    }

    /// Requests one entry from the client and waits until it arrived.
    fn fetch(&self, index: u32) -> windows::core::Result<()> {
        let failed = |message: String| {
            tracing::warn!(entry = index, %message, "a file the client copied did not arrive");
            windows::core::Error::new(E_FAIL, message)
        };
        let (reply, answer) = crossbeam_channel::bounded(1);
        let request = EntryRequest { list: self.list.list, entry: index, folder: self.folder.clone(), reply };
        self.requests.send(request).map_err(|_| failed("the helper stopped".into()))?;
        answer.recv().map_err(|_| failed("the helper stopped".into()))?.map_err(failed)
    }
}

impl IDataObject_Impl for VirtualFiles_Impl {
    fn GetData(&self, format: *const FORMATETC) -> windows::core::Result<STGMEDIUM> {
        let format = unsafe { &*format };
        if !self.supports(format) {
            return Err(DV_E_FORMATETC.into());
        }
        if format.cfFormat == self.formats.descriptor {
            hglobal_medium(&self.descriptor())
        } else if format.cfFormat == self.formats.drop_effect {
            hglobal_medium(&DROPEFFECT_COPY.0.to_le_bytes())
        } else {
            self.contents(format.lindex).inspect_err(|error| {
                tracing::warn!(position = format.lindex, %error, "a pasted file cannot be read");
            })
        }
    }

    fn GetDataHere(&self, _format: *const FORMATETC, _medium: *mut STGMEDIUM) -> windows::core::Result<()> {
        Err(E_NOTIMPL.into())
    }

    fn QueryGetData(&self, format: *const FORMATETC) -> HRESULT {
        if self.supports(unsafe { &*format }) { S_OK } else { DV_E_FORMATETC }
    }

    fn GetCanonicalFormatEtc(&self, _format: *const FORMATETC, _canonical: *mut FORMATETC) -> HRESULT {
        E_NOTIMPL
    }

    fn SetData(
        &self,
        _format: *const FORMATETC,
        _medium: *const STGMEDIUM,
        _release: BOOL,
    ) -> windows::core::Result<()> {
        Err(E_NOTIMPL.into())
    }

    fn EnumFormatEtc(&self, direction: u32) -> windows::core::Result<IEnumFORMATETC> {
        if direction != DATADIR_GET.0 as u32 {
            return Err(E_NOTIMPL.into());
        }
        unsafe { SHCreateStdEnumFmtEtc(&self.formats.all()) }
    }

    fn DAdvise(&self, _format: *const FORMATETC, _advf: u32, _sink: Ref<IAdviseSink>) -> windows::core::Result<u32> {
        Err(OLE_E_ADVISENOTSUPPORTED.into())
    }

    fn DUnadvise(&self, _connection: u32) -> windows::core::Result<()> {
        Err(OLE_E_ADVISENOTSUPPORTED.into())
    }

    fn EnumDAdvise(&self) -> windows::core::Result<IEnumSTATDATA> {
        Err(OLE_E_ADVISENOTSUPPORTED.into())
    }
}

/// Moves data into global memory, which the receiver of the medium frees.
fn hglobal_medium(bytes: &[u8]) -> windows::core::Result<STGMEDIUM> {
    unsafe {
        let memory = GlobalAlloc(GMEM_MOVEABLE, bytes.len())?;
        let pointer = GlobalLock(memory) as *mut u8;
        if pointer.is_null() {
            let error = windows::core::Error::from_win32();
            let _ = GlobalFree(Some(memory));
            return Err(error);
        }
        std::ptr::copy_nonoverlapping(bytes.as_ptr(), pointer, bytes.len());
        let _ = GlobalUnlock(memory);
        Ok(STGMEDIUM {
            tymed: TYMED_HGLOBAL.0 as u32,
            u: STGMEDIUM_0 { hGlobal: memory },
            pUnkForRelease: ManuallyDrop::new(None),
        })
    }
}

/// A list path with forward slashes as a relative Windows path.
fn windows_path(portable: &str) -> String {
    portable.replace('/', "\\")
}
