// SPDX-License-Identifier: MPL-2.0

//! The dialog for attended requests, design document 06.
//!
//! The helper runs with the token of the person signed in at the console,
//! so its dialog appears on their desktop. Each request gets a task dialog
//! on its own thread. It stays on top, has Decline as its default button,
//! and counts down the time left in its footer. Its buttons wait a second
//! before they take clicks and keys, so a key the person was pressing in
//! another window as the dialog appeared does not answer it. A dialog that
//! the host closes, or whose time runs out, sends no reply, since the host
//! already answered the client.

use std::cell::Cell;
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, Ordering};
use std::time::{Duration, Instant};

use arc_proto::v1::{ApprovalChoice, ApprovalPrompt, ApprovalReply};
use crossbeam_channel::Sender;
use windows::Win32::Foundation::{HWND, LPARAM, S_OK, WPARAM};
use windows::Win32::UI::Controls::{
    TASKDIALOG_BUTTON, TASKDIALOG_NOTIFICATIONS, TASKDIALOGCONFIG, TASKDIALOGCONFIG_0, TD_WARNING_ICON, TDE_FOOTER,
    TDF_ALLOW_DIALOG_CANCELLATION, TDF_CALLBACK_TIMER, TDM_CLICK_BUTTON, TDM_ENABLE_BUTTON, TDM_UPDATE_ELEMENT_TEXT,
    TDN_CREATED, TDN_TIMER, TaskDialogIndirect,
};
use windows::Win32::UI::WindowsAndMessaging::{
    HWND_TOPMOST, IDCANCEL, SWP_NOMOVE, SWP_NOSIZE, SendMessageW, SetWindowPos,
};
use windows::core::{HRESULT, HSTRING, PCWSTR, w};

const ALLOW: i32 = 100;
const ALLOW_VIEW_ONLY: i32 = 101;
const DECLINE: i32 = 102;

/// Names from the client appear in the dialog with at most this many characters.
const MAX_SHOWN_CHARS: usize = 64;

/// How long the buttons wait after the dialog appears.
const BUTTON_DELAY: Duration = Duration::from_secs(1);

/// An open dialog.
pub struct ApprovalDialog {
    pub request: u64,
    closed: Arc<AtomicBool>,
}

impl ApprovalDialog {
    /// Closes the dialog without a reply.
    pub fn close(&self) {
        self.closed.store(true, Ordering::Release);
    }
}

/// Shows the request, and sends the person's choice to `replies`.
pub fn show(prompt: ApprovalPrompt, replies: Sender<ApprovalReply>) -> anyhow::Result<ApprovalDialog> {
    let closed = Arc::new(AtomicBool::new(false));
    let dialog = ApprovalDialog { request: prompt.request, closed: closed.clone() };
    std::thread::Builder::new().name("approval".into()).spawn(move || match run(&prompt, &closed) {
        Ok(Some(choice)) => {
            let _ = replies.send(ApprovalReply { request: prompt.request, choice: choice as i32 });
        }
        Ok(None) => {}
        Err(error) => tracing::warn!(%error, "the dialog for an attended request failed"),
    })?;
    Ok(dialog)
}

/// What the timer callback needs.
struct Countdown<'a> {
    closed: &'a AtomicBool,
    shown_at: Instant,
    deadline: Instant,
    /// The seconds the footer shows.
    shown: Cell<u64>,
    buttons: Vec<i32>,
    /// The buttons take clicks and keys.
    enabled: Cell<bool>,
}

/// Runs the dialog until the person chooses, or until it closes without a choice.
fn run(prompt: &ApprovalPrompt, closed: &AtomicBool) -> windows::core::Result<Option<ApprovalChoice>> {
    let requester = shown(&prompt.requester_name);
    let instruction = HSTRING::from(if prompt.control {
        format!("{requester} asks to control this computer")
    } else {
        format!("{requester} asks to see this computer's screen")
    });
    let content = HSTRING::from(format!(
        "Device: {}\nDevice key: {}\n\nAllow only a request you expect from someone you know.",
        shown(&prompt.device_name),
        prompt.fingerprint
    ));
    let footer = HSTRING::from(footer_text(prompt.seconds as u64));
    let allow = HSTRING::from(if prompt.control { "Allow control" } else { "Allow" });
    let mut buttons = vec![TASKDIALOG_BUTTON { nButtonID: ALLOW, pszButtonText: PCWSTR(allow.as_ptr()) }];
    if prompt.control {
        buttons.push(TASKDIALOG_BUTTON { nButtonID: ALLOW_VIEW_ONLY, pszButtonText: w!("Allow view only") });
    }
    buttons.push(TASKDIALOG_BUTTON { nButtonID: DECLINE, pszButtonText: w!("Decline") });
    let countdown = Countdown {
        closed,
        shown_at: Instant::now(),
        deadline: Instant::now() + Duration::from_secs(prompt.seconds as u64),
        shown: Cell::new(prompt.seconds as u64),
        buttons: buttons.iter().map(|button| button.nButtonID).collect(),
        enabled: Cell::new(false),
    };
    let config = TASKDIALOGCONFIG {
        cbSize: size_of::<TASKDIALOGCONFIG>() as u32,
        dwFlags: TDF_CALLBACK_TIMER | TDF_ALLOW_DIALOG_CANCELLATION,
        pszWindowTitle: w!("DesktopArc"),
        Anonymous1: TASKDIALOGCONFIG_0 { pszMainIcon: TD_WARNING_ICON },
        pszMainInstruction: PCWSTR(instruction.as_ptr()),
        pszContent: PCWSTR(content.as_ptr()),
        cButtons: buttons.len() as u32,
        pButtons: buttons.as_ptr(),
        nDefaultButton: DECLINE,
        pszFooter: PCWSTR(footer.as_ptr()),
        pfCallback: Some(callback),
        lpCallbackData: &countdown as *const Countdown as isize,
        ..Default::default()
    };
    let mut button = 0;
    unsafe { TaskDialogIndirect(&config, Some(&mut button), None, None)? };
    if closed.load(Ordering::Acquire) {
        return Ok(None);
    }
    // Escape and the close button decline.
    Ok(Some(match button {
        ALLOW => ApprovalChoice::Allow,
        ALLOW_VIEW_ONLY => ApprovalChoice::AllowViewOnly,
        _ => ApprovalChoice::Decline,
    }))
}

unsafe extern "system" fn callback(
    hwnd: HWND,
    notification: TASKDIALOG_NOTIFICATIONS,
    _wparam: WPARAM,
    _lparam: LPARAM,
    data: isize,
) -> HRESULT {
    let countdown = unsafe { &*(data as *const Countdown) };
    match notification {
        TDN_CREATED => unsafe {
            let _ = SetWindowPos(hwnd, Some(HWND_TOPMOST), 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
            enable_buttons(hwnd, countdown, false);
        },
        TDN_TIMER => {
            if !countdown.enabled.get() && countdown.shown_at.elapsed() >= BUTTON_DELAY {
                enable_buttons(hwnd, countdown, true);
            }
            let left = countdown.deadline.saturating_duration_since(Instant::now());
            if countdown.closed.load(Ordering::Acquire) || left.is_zero() {
                countdown.closed.store(true, Ordering::Release);
                unsafe { SendMessageW(hwnd, TDM_CLICK_BUTTON.0 as u32, Some(WPARAM(IDCANCEL.0 as usize)), None) };
            } else {
                let seconds = left.as_millis().div_ceil(1000) as u64;
                if seconds != countdown.shown.get() {
                    countdown.shown.set(seconds);
                    let text = HSTRING::from(footer_text(seconds));
                    unsafe {
                        SendMessageW(
                            hwnd,
                            TDM_UPDATE_ELEMENT_TEXT.0 as u32,
                            Some(WPARAM(TDE_FOOTER.0 as usize)),
                            Some(LPARAM(text.as_ptr() as isize)),
                        )
                    };
                }
            }
        }
        _ => {}
    }
    S_OK
}

fn enable_buttons(hwnd: HWND, countdown: &Countdown, enabled: bool) {
    for &button in &countdown.buttons {
        unsafe {
            SendMessageW(
                hwnd,
                TDM_ENABLE_BUTTON.0 as u32,
                Some(WPARAM(button as usize)),
                Some(LPARAM(enabled as isize)),
            )
        };
    }
    countdown.enabled.set(enabled);
}

fn footer_text(seconds: u64) -> String {
    format!("The request is declined in {seconds} seconds unless you answer.")
}

/// Text from the client, on one line and shortened, so it cannot add lines
/// of its own to the dialog.
fn shown(text: &str) -> String {
    text.chars().map(|character| if character.is_control() { ' ' } else { character }).take(MAX_SHOWN_CHARS).collect()
}
