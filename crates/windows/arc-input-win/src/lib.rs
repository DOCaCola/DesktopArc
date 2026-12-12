// SPDX-License-Identifier: MPL-2.0

//! Input injection on Windows hosts, design documents 05 and 11.
//!
//! Keys go in by scan code, so the host's keyboard layout decides the
//! character. Pointer records carry positions relative to a streamed
//! display, which the injector maps onto the virtual desktop. The injector
//! remembers held keys and buttons so a session can release them when the
//! client gives up input or disconnects.
//!
//! Pen records go to a synthetic pen device, design document 17, which the
//! injector creates with the first pen record of a session. Touch frames go
//! to a synthetic touch screen, created with the first finger of a session.
//!
//! Keyboard events go in a short time apart. Apps such as the Windows 11
//! Notepad take a key from their queue at once but read the modifier state
//! and the character of a Unicode key later, so keys that follow too closely
//! lose Shift or turn into the character of a later key.

use std::collections::HashMap;
use std::sync::atomic::{AtomicU32, Ordering};
use std::time::{Duration, Instant};

use arc_keymap::windows::{WindowsKey, key_for_usage};
use arc_proto::input::{InputKind, InputRecord, button, pen, sequence_after, touch, wheel_axis};
use arc_proto::v1::LockKeys;
use windows::Win32::Foundation::{POINT, RECT};
use windows::Win32::System::Shutdown::LockWorkStation;
use windows::Win32::System::SystemInformation::GetTickCount;
use windows::Win32::UI::Controls::{
    CreateSyntheticPointerDevice, HSYNTHETICPOINTERDEVICE, POINTER_FEEDBACK_DEFAULT, POINTER_TYPE_INFO,
    POINTER_TYPE_INFO_0,
};
use windows::Win32::UI::Input::KeyboardAndMouse::{
    GetKeyState, GetKeyboardLayout, GetLastInputInfo, HKL, INPUT, INPUT_0, INPUT_KEYBOARD, INPUT_MOUSE,
    KEYBD_EVENT_FLAGS, KEYBDINPUT, KEYEVENTF_EXTENDEDKEY, KEYEVENTF_KEYUP, KEYEVENTF_SCANCODE, KEYEVENTF_UNICODE,
    LASTINPUTINFO, MAPVK_VK_TO_VSC, MOUSE_EVENT_FLAGS, MOUSEEVENTF_ABSOLUTE, MOUSEEVENTF_HWHEEL, MOUSEEVENTF_LEFTDOWN,
    MOUSEEVENTF_LEFTUP, MOUSEEVENTF_MIDDLEDOWN, MOUSEEVENTF_MIDDLEUP, MOUSEEVENTF_MOVE, MOUSEEVENTF_RIGHTDOWN,
    MOUSEEVENTF_RIGHTUP, MOUSEEVENTF_VIRTUALDESK, MOUSEEVENTF_WHEEL, MOUSEEVENTF_XDOWN, MOUSEEVENTF_XUP, MOUSEINPUT,
    MapVirtualKeyExW, SendInput, ToUnicodeEx, VIRTUAL_KEY, VK_CAPITAL, VK_LSHIFT, VK_NUMLOCK, VK_SCROLL, VK_SHIFT,
    VkKeyScanExW,
};
use windows::Win32::UI::Input::Pointer::{
    InjectSyntheticPointerInput, POINTER_FLAG_DOWN, POINTER_FLAG_INCONTACT, POINTER_FLAG_INRANGE, POINTER_FLAG_PRIMARY,
    POINTER_FLAG_UP, POINTER_FLAG_UPDATE, POINTER_FLAGS, POINTER_INFO, POINTER_PEN_INFO, POINTER_TOUCH_INFO,
};
use windows::Win32::UI::WindowsAndMessaging::{
    GetForegroundWindow, GetSystemMetrics, GetWindowThreadProcessId, PEN_FLAG_BARREL, PEN_FLAG_ERASER,
    PEN_FLAG_INVERTED, PEN_MASK_PRESSURE, PEN_MASK_ROTATION, PEN_MASK_TILT_X, PEN_MASK_TILT_Y, PT_PEN, PT_TOUCH,
    SM_CXVIRTUALSCREEN, SM_CYVIRTUALSCREEN, SM_XVIRTUALSCREEN, SM_YVIRTUALSCREEN,
};
use windows::core::Owned;

/// Scan code of Caps Lock.
const CAPS_LOCK_SCAN: u16 = 0x3A;

/// Scan code of Left Shift.
const LEFT_SHIFT_SCAN: u16 = 0x2A;

/// Least time from a key event to the next keyboard event. Key strokes
/// 5 ms apart kept their characters and their Shift in Notepad.
const KEY_SPACING: Duration = Duration::from_millis(8);

/// Least time from a Unicode key event to the next keyboard event. Unicode
/// keys 5 ms apart still turned into later characters in Notepad, 10 ms
/// apart they did not.
const UNICODE_SPACING: Duration = Duration::from_millis(16);

/// `ToUnicodeEx` flag that leaves the keyboard state, including a pending
/// dead key, as it is.
const TO_UNICODE_KEEP_STATE: u32 = 0x4;

/// `mouseData` values of the two extra buttons.
const XBUTTON1: u32 = 1;
const XBUTTON2: u32 = 2;

/// Tick count when this process last injected input.
static LAST_INJECTION_TICK: AtomicU32 = AtomicU32::new(0);

/// Injected input shows up in the session's last input time shortly after
/// `SendInput` returns, so input this close after an injection counts as injected.
const INJECTION_SLACK_MS: i32 = 250;

/// Windows cancels touch contacts it hears nothing about for a while, so
/// fingers that stay still go in again this often.
const TOUCH_REPEAT: Duration = Duration::from_millis(100);

#[derive(Debug, thiserror::Error)]
pub enum InputError {
    /// Windows blocks injection into another desktop, such as the secure
    /// desktop after a switch. The caller re-attaches to the input desktop
    /// and tries again.
    #[error("SendInput injected {sent} of {expected} events")]
    Blocked { sent: u32, expected: u32 },
    /// Windows refused a pen sample or a touch frame, which also happens on
    /// another desktop.
    #[error("pointer injection failed: {0}")]
    PointerRefused(windows::core::Error),
    #[error("Windows call failed: {0}")]
    Windows(#[from] windows::core::Error),
}

/// Running totals of relative motion within one capture epoch.
#[derive(Clone, Copy, Debug)]
struct RelativeTotals {
    epoch: u16,
    x: u16,
    y: u16,
}

/// The session's synthetic pen and its state after the last sample.
#[derive(Debug)]
struct Pen {
    device: Owned<HSYNTHETICPOINTERDEVICE>,
    in_range: bool,
    /// The tip or the eraser touches the tablet.
    touching: bool,
    /// Where the last sample put the pen, in virtual desktop pixels.
    location: POINT,
}

/// The session's synthetic touch screen and the fingers on it, by contact
/// id, in virtual desktop pixels.
#[derive(Debug)]
struct Touch {
    device: Owned<HSYNTHETICPOINTERDEVICE>,
    /// Fingers of the frame whose records arrive.
    pending: Vec<(u32, POINT)>,
    /// Fingers the last injected frame left on the screen.
    down: Vec<(u32, POINT)>,
    injected_at: Instant,
}

/// Applies input records of one session.
#[derive(Debug, Default)]
pub struct Injector {
    /// Desktop rectangle of each streamed display, by display index.
    displays: HashMap<u8, RECT>,
    held_keys: Vec<WindowsKey>,
    held_buttons: Vec<u16>,
    last_pointer_sequence: Option<u32>,
    relative: Option<RelativeTotals>,
    /// The last pointer record was relative motion, so the client captures
    /// the mouse and button records leave the cursor where the game put it.
    relative_mode: bool,
    pen: Option<Pen>,
    touch: Option<Touch>,
    /// When the next keyboard event may go in.
    keyboard_ready_at: Option<Instant>,
}

impl Injector {
    pub fn new() -> Injector {
        Injector::default()
    }

    /// Sets the desktop rectangle of each streamed display.
    pub fn set_displays(&mut self, displays: Vec<(u8, RECT)>) {
        self.displays = displays.into_iter().collect();
    }

    /// Sequence number of the last pointer record applied, which cursor
    /// position updates carry back to the client.
    pub fn last_pointer_sequence(&self) -> u32 {
        self.last_pointer_sequence.unwrap_or(0)
    }

    /// Applies one record from the input or pointer channel.
    pub fn apply(&mut self, record: &InputRecord) -> Result<(), InputError> {
        match record.kind {
            InputKind::KeyDown => self.key(record.code, true),
            InputKind::KeyUp => self.key(record.code, false),
            InputKind::PointerMove => {
                if !self.accept_pointer_sequence(record.sequence) {
                    return Ok(());
                }
                self.relative_mode = false;
                self.move_to(record.display, record.x, record.y)
            }
            InputKind::RelativeMove => {
                if !self.accept_pointer_sequence(record.sequence) {
                    return Ok(());
                }
                self.relative_mode = true;
                self.relative_move(record.code, record.x, record.y)
            }
            InputKind::ButtonDown => self.button(record, true),
            InputKind::ButtonUp => self.button(record, false),
            InputKind::Wheel => self.wheel(record.code, record.value),
            InputKind::Text => self.text(record.value as u32),
            InputKind::ReleaseAll => self.release_all(),
            InputKind::Pen => self.pen(record),
            InputKind::PenLeave => self.pen_leave(),
            InputKind::Touch => self.touch_contact(record),
            InputKind::TouchFrame => self.touch_frame(),
        }
    }

    /// Lifts the pen and every finger and releases every key and button this injector holds
    /// down. The lists stay until the release went in, so a retry after a
    /// desktop switch releases the same keys.
    pub fn release_all(&mut self) -> Result<(), InputError> {
        self.pen_leave()?;
        if let Some(touch) = &mut self.touch {
            touch.pending.clear();
            touch.inject(Vec::new())?;
        }
        let mut inputs: Vec<INPUT> = self.held_keys.iter().rev().map(|&key| key_input(key, false)).collect();
        for &code in &self.held_buttons {
            if let Some((flags, data)) = button_flags(code, false) {
                inputs.push(mouse_input(0, 0, data, flags));
            }
        }
        send(&inputs)?;
        self.held_keys.clear();
        self.held_buttons.clear();
        Ok(())
    }

    /// Clears the state of a session that ended, after releasing held input,
    /// and removes the session's pen and touch devices.
    pub fn reset(&mut self) -> Result<(), InputError> {
        let released = self.release_all();
        self.last_pointer_sequence = None;
        self.relative = None;
        self.relative_mode = false;
        self.pen = None;
        self.touch = None;
        released
    }

    /// Toggles Caps Lock when the host's state differs from the client's.
    pub fn sync_caps_lock(&mut self, caps_lock: bool) -> Result<(), InputError> {
        if lock_keys().caps_lock == caps_lock {
            return Ok(());
        }
        let key = WindowsKey::Scan { code: CAPS_LOCK_SCAN, extended: false };
        send(&[key_input(key, true), key_input(key, false)])
    }

    /// When the fingers on the screen go in again, while fingers are down.
    pub fn touch_repeat_due(&self) -> Option<Instant> {
        let touch = self.touch.as_ref().filter(|touch| !touch.down.is_empty())?;
        Some(touch.injected_at + TOUCH_REPEAT)
    }

    /// Injects the fingers on the screen again where they are.
    pub fn repeat_touch(&mut self) -> Result<(), InputError> {
        let Some(touch) = &mut self.touch else {
            return Ok(());
        };
        touch.inject(touch.down.clone())
    }

    fn accept_pointer_sequence(&mut self, sequence: u32) -> bool {
        if self.last_pointer_sequence.is_some_and(|last| !sequence_after(sequence, last)) {
            return false;
        }
        self.last_pointer_sequence = Some(sequence);
        true
    }

    fn key(&mut self, usage: u16, down: bool) -> Result<(), InputError> {
        let Some(key) = key_for_usage(usage) else {
            return Ok(());
        };
        if down && !self.held_keys.contains(&key) {
            self.held_keys.push(key);
        }
        if !down {
            self.held_keys.retain(|held| *held != key);
        }
        self.send_keyboard(key_input(key, down), KEY_SPACING)
    }

    fn move_to(&mut self, display: u8, x: u16, y: u16) -> Result<(), InputError> {
        let Some((dx, dy)) = self.virtual_desk_position(display, x, y) else {
            return Ok(());
        };
        send(&[mouse_input(dx, dy, 0, MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK)])
    }

    /// Applies the difference between the record's totals and the last
    /// applied totals of the same epoch. A record of a new epoch counts from
    /// zero, so the motion of a lost record arrives with the next one.
    fn relative_move(&mut self, epoch: u16, x: u16, y: u16) -> Result<(), InputError> {
        let (last_x, last_y) = match self.relative {
            Some(totals) if totals.epoch == epoch => (totals.x, totals.y),
            _ => (0, 0),
        };
        self.relative = Some(RelativeTotals { epoch, x, y });
        let dx = x.wrapping_sub(last_x) as i16 as i32;
        let dy = y.wrapping_sub(last_y) as i16 as i32;
        if dx == 0 && dy == 0 {
            return Ok(());
        }
        send(&[mouse_input(dx, dy, 0, MOUSEEVENTF_MOVE)])
    }

    /// Button records carry their own position, so a click lands where the
    /// client clicked even when the pointer record before it was lost.
    fn button(&mut self, record: &InputRecord, down: bool) -> Result<(), InputError> {
        let Some((flags, data)) = button_flags(record.code, down) else {
            return Ok(());
        };
        let mut inputs = Vec::with_capacity(2);
        if !self.relative_mode {
            if let Some((dx, dy)) = self.virtual_desk_position(record.display, record.x, record.y) {
                inputs.push(mouse_input(dx, dy, 0, MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK));
            }
        }
        inputs.push(mouse_input(0, 0, data, flags));
        if down && !self.held_buttons.contains(&record.code) {
            self.held_buttons.push(record.code);
        }
        if !down {
            self.held_buttons.retain(|held| *held != record.code);
        }
        send(&inputs)
    }

    fn wheel(&mut self, axis: u16, delta: i32) -> Result<(), InputError> {
        let flags = match axis {
            wheel_axis::VERTICAL => MOUSEEVENTF_WHEEL,
            wheel_axis::HORIZONTAL => MOUSEEVENTF_HWHEEL,
            _ => return Ok(()),
        };
        send(&[mouse_input(0, 0, delta as u32, flags)])
    }

    /// Types one Unicode scalar. A character that a key of the foreground
    /// window's keyboard layout types, alone or with Shift, goes in as that
    /// key stroke, which apps that ignore Unicode keys also take. Other
    /// characters, and all while the client holds keys, go in as Unicode
    /// keys, as a surrogate pair outside the basic plane.
    fn text(&mut self, scalar: u32) -> Result<(), InputError> {
        let Some(character) = char::from_u32(scalar) else {
            return Ok(());
        };
        if let Some(stroke) = self.held_keys.is_empty().then(|| layout_stroke(character)).flatten() {
            return self.type_stroke(stroke);
        }
        let mut units = [0u16; 2];
        for &unit in character.encode_utf16(&mut units).iter() {
            self.send_keyboard(keyboard(VIRTUAL_KEY(0), unit, KEYEVENTF_UNICODE), UNICODE_SPACING)?;
            self.send_keyboard(keyboard(VIRTUAL_KEY(0), unit, KEYEVENTF_UNICODE | KEYEVENTF_KEYUP), UNICODE_SPACING)?;
        }
        Ok(())
    }

    /// Presses and releases a key of the layout, inside Left Shift when the
    /// character needs it.
    fn type_stroke(&mut self, stroke: KeyStroke) -> Result<(), InputError> {
        let shift = |flags| keyboard(VK_LSHIFT, LEFT_SHIFT_SCAN, flags);
        if stroke.shift {
            self.send_keyboard(shift(KEYBD_EVENT_FLAGS(0)), KEY_SPACING)?;
        }
        self.send_keyboard(keyboard(stroke.virtual_key, stroke.scan, KEYBD_EVENT_FLAGS(0)), KEY_SPACING)?;
        self.send_keyboard(keyboard(stroke.virtual_key, stroke.scan, KEYEVENTF_KEYUP), KEY_SPACING)?;
        if stroke.shift {
            self.send_keyboard(shift(KEYEVENTF_KEYUP), KEY_SPACING)?;
        }
        Ok(())
    }

    /// Injects one keyboard event once the previous one is far enough back,
    /// and keeps the next one `spacing` away.
    fn send_keyboard(&mut self, input: INPUT, spacing: Duration) -> Result<(), InputError> {
        if let Some(wait) = self.keyboard_ready_at.and_then(|ready| ready.checked_duration_since(Instant::now())) {
            std::thread::sleep(wait);
        }
        send(&[input])?;
        self.keyboard_ready_at = Some(Instant::now() + spacing);
        Ok(())
    }

    /// Maps a position from 0 to 65535 across a display to the normalized
    /// coordinates of `MOUSEEVENTF_VIRTUALDESK`.
    fn virtual_desk_position(&self, display: u8, x: u16, y: u16) -> Option<(i32, i32)> {
        let pixel = self.desktop_pixel(display, x, y)?;
        let (left, top, width, height) = unsafe {
            (
                GetSystemMetrics(SM_XVIRTUALSCREEN) as i64,
                GetSystemMetrics(SM_YVIRTUALSCREEN) as i64,
                GetSystemMetrics(SM_CXVIRTUALSCREEN) as i64,
                GetSystemMetrics(SM_CYVIRTUALSCREEN) as i64,
            )
        };
        let normalized_x = (pixel.x as i64 - left) * 65535 / (width - 1).max(1);
        let normalized_y = (pixel.y as i64 - top) * 65535 / (height - 1).max(1);
        Some((normalized_x as i32, normalized_y as i32))
    }

    /// The virtual desktop pixel of a position on a streamed display.
    fn desktop_pixel(&self, display: u8, x: u16, y: u16) -> Option<POINT> {
        let rect = self.displays.get(&display)?;
        let pixel_x = rect.left as i64 + x as i64 * (rect.right - rect.left - 1).max(0) as i64 / 65535;
        let pixel_y = rect.top as i64 + y as i64 * (rect.bottom - rect.top - 1).max(0) as i64 / 65535;
        Some(POINT { x: pixel_x as i32, y: pixel_y as i32 })
    }

    /// Injects one pen sample. The pointer flags follow the contact from the
    /// last sample to this one, as hovering, down, update while touching, or up.
    fn pen(&mut self, record: &InputRecord) -> Result<(), InputError> {
        let Some(location) = self.desktop_pixel(record.display, record.x, record.y) else {
            return Ok(());
        };
        let pen = match self.pen.take() {
            Some(pen) => pen,
            None => Pen::create()?,
        };
        let pen = self.pen.insert(pen);
        let touching = record.buttons & (pen::TOUCHING | pen::ERASING) != 0;
        let flags = match (pen.touching, touching) {
            (false, true) => POINTER_FLAG_DOWN | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT,
            (true, true) => POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT,
            (true, false) => POINTER_FLAG_UP | POINTER_FLAG_INRANGE,
            (false, false) => POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE,
        };
        pen.location = location;
        pen.inject(flags, Some(record))?;
        pen.in_range = true;
        pen.touching = touching;
        Ok(())
    }

    /// Lifts the pen when it touches and takes it out of range.
    fn pen_leave(&mut self) -> Result<(), InputError> {
        let Some(pen) = self.pen.as_mut().filter(|pen| pen.in_range) else {
            return Ok(());
        };
        if pen.touching {
            pen.inject(POINTER_FLAG_UP | POINTER_FLAG_INRANGE, None)?;
            pen.touching = false;
        }
        pen.inject(POINTER_FLAG_UPDATE, None)?;
        pen.in_range = false;
        Ok(())
    }

    /// Adds a finger to the frame whose records arrive.
    fn touch_contact(&mut self, record: &InputRecord) -> Result<(), InputError> {
        let Some(location) = self.desktop_pixel(record.display, record.x, record.y) else {
            return Ok(());
        };
        if record.code >= touch::MAX_CONTACTS {
            return Ok(());
        }
        let touch = match self.touch.take() {
            Some(touch) => touch,
            None => Touch::create()?,
        };
        let touch = self.touch.insert(touch);
        let id = u32::from(record.code);
        touch.pending.retain(|&(pending, _)| pending != id);
        touch.pending.push((id, location));
        Ok(())
    }

    /// Injects the frame whose finger records arrived. The fingers stay
    /// pending until the frame went in, so a retry after a desktop switch
    /// injects the same frame.
    fn touch_frame(&mut self) -> Result<(), InputError> {
        let Some(touch) = &mut self.touch else {
            return Ok(());
        };
        touch.inject(touch.pending.clone())?;
        touch.pending.clear();
        Ok(())
    }
}

impl Pen {
    fn create() -> Result<Pen, InputError> {
        let device = unsafe { CreateSyntheticPointerDevice(PT_PEN, 1, POINTER_FEEDBACK_DEFAULT)? };
        Ok(Pen { device: unsafe { Owned::new(device) }, in_range: false, touching: false, location: POINT::default() })
    }

    /// Injects a sample at the pen's location. Samples without a record lift
    /// the pen or take it out of range, with no pressure, tilt, or buttons.
    fn inject(&self, flags: POINTER_FLAGS, record: Option<&InputRecord>) -> Result<(), InputError> {
        let mut info = POINTER_PEN_INFO {
            pointerInfo: POINTER_INFO {
                pointerType: PT_PEN,
                pointerFlags: flags,
                ptPixelLocation: self.location,
                ..Default::default()
            },
            ..Default::default()
        };
        if let Some(record) = record {
            let (tilt_x, tilt_y, rotation) = pen::unpack_value(record.value);
            let buttons =
                [(pen::BARREL, PEN_FLAG_BARREL), (pen::INVERTED, PEN_FLAG_INVERTED), (pen::ERASING, PEN_FLAG_ERASER)];
            info.penFlags = buttons
                .into_iter()
                .filter(|(bit, _)| record.buttons & bit != 0)
                .fold(0, |flags, (_, flag)| flags | flag);
            info.penMask = PEN_MASK_PRESSURE | PEN_MASK_ROTATION | PEN_MASK_TILT_X | PEN_MASK_TILT_Y;
            // Windows refuses samples outside these ranges.
            info.pressure = record.code.min(pen::MAX_PRESSURE) as u32;
            info.rotation = rotation as u32 % 360;
            info.tiltX = tilt_x.clamp(-90, 90) as i32;
            info.tiltY = tilt_y.clamp(-90, 90) as i32;
        }
        let sample = POINTER_TYPE_INFO { r#type: PT_PEN, Anonymous: POINTER_TYPE_INFO_0 { penInfo: info } };
        let result = unsafe { InjectSyntheticPointerInput(*self.device, &[sample]) };
        LAST_INJECTION_TICK.store(unsafe { GetTickCount() }, Ordering::Relaxed);
        result.map_err(InputError::PointerRefused)
    }
}

impl Touch {
    fn create() -> Result<Touch, InputError> {
        let contacts = u32::from(touch::MAX_CONTACTS);
        let device = unsafe { CreateSyntheticPointerDevice(PT_TOUCH, contacts, POINTER_FEEDBACK_DEFAULT)? };
        Ok(Touch {
            device: unsafe { Owned::new(device) },
            pending: Vec::new(),
            down: Vec::new(),
            injected_at: Instant::now(),
        })
    }

    /// Injects one frame with these fingers on the screen. Fingers that were
    /// down move, new ones land, and fingers missing from the frame lift
    /// where they were. The lowest id is the primary contact.
    fn inject(&mut self, fingers: Vec<(u32, POINT)>) -> Result<(), InputError> {
        let was_down = |id: u32| self.down.iter().any(|&(down, _)| down == id);
        let mut contacts: Vec<(u32, POINT, POINTER_FLAGS)> = fingers
            .iter()
            .map(|&(id, location)| {
                let flags = if was_down(id) { POINTER_FLAG_UPDATE } else { POINTER_FLAG_DOWN };
                (id, location, flags | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT)
            })
            .collect();
        for &(id, location) in &self.down {
            if !fingers.iter().any(|&(finger, _)| finger == id) {
                contacts.push((id, location, POINTER_FLAG_UP));
            }
        }
        let Some(primary) = contacts.iter().map(|&(id, _, _)| id).min() else {
            return Ok(());
        };
        let frame: Vec<POINTER_TYPE_INFO> = contacts
            .into_iter()
            .map(|(id, location, flags)| {
                let flags = if id == primary { flags | POINTER_FLAG_PRIMARY } else { flags };
                let info = POINTER_TOUCH_INFO {
                    pointerInfo: POINTER_INFO {
                        pointerType: PT_TOUCH,
                        pointerId: id,
                        pointerFlags: flags,
                        ptPixelLocation: location,
                        ..Default::default()
                    },
                    ..Default::default()
                };
                POINTER_TYPE_INFO { r#type: PT_TOUCH, Anonymous: POINTER_TYPE_INFO_0 { touchInfo: info } }
            })
            .collect();
        let result = unsafe { InjectSyntheticPointerInput(*self.device, &frame) };
        LAST_INJECTION_TICK.store(unsafe { GetTickCount() }, Ordering::Relaxed);
        // A refused frame waits for the next repeat, so a desktop that
        // refuses touch does not keep the input thread busy.
        self.injected_at = Instant::now();
        result.map_err(InputError::PointerRefused)?;
        self.down = fingers;
        Ok(())
    }
}

/// Caps Lock, Num Lock, and Scroll Lock as the host sees them.
pub fn lock_keys() -> LockKeys {
    let toggled = |key: VIRTUAL_KEY| unsafe { GetKeyState(key.0 as i32) } & 1 != 0;
    LockKeys { caps_lock: toggled(VK_CAPITAL), num_lock: toggled(VK_NUMLOCK), scroll_lock: toggled(VK_SCROLL) }
}

#[link(name = "sas")]
unsafe extern "system" {
    /// `AsUser` is a Win32 BOOL, FALSE for a caller that runs as a service.
    fn SendSAS(as_user: i32);
}

/// Sends Ctrl+Alt+Del. Only the service calls this, and the software SAS
/// generation policy must allow services, design document 06.
pub fn send_sas() {
    unsafe { SendSAS(0) }
}

/// Locks the console session. The agent calls this inside that session.
pub fn lock_workstation() -> windows::core::Result<()> {
    unsafe { LockWorkStation() }
}

fn send(inputs: &[INPUT]) -> Result<(), InputError> {
    if inputs.is_empty() {
        return Ok(());
    }
    let sent = unsafe { SendInput(inputs, std::mem::size_of::<INPUT>() as i32) };
    LAST_INJECTION_TICK.store(unsafe { GetTickCount() }, Ordering::Relaxed);
    if sent as usize != inputs.len() {
        return Err(InputError::Blocked { sent, expected: inputs.len() as u32 });
    }
    Ok(())
}

/// The newest input from the computer's own keyboard and mouse.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct LocalInput {
    /// `GetTickCount` when the input happened.
    pub tick: u32,
    pub age_ms: u32,
}

/// The session's last input, unless this process injected it. Windows keeps
/// one last input time for the session, so local input that came before the
/// latest injection is hidden behind it.
pub fn last_local_input() -> Option<LocalInput> {
    let mut info = LASTINPUTINFO { cbSize: std::mem::size_of::<LASTINPUTINFO>() as u32, dwTime: 0 };
    if !unsafe { GetLastInputInfo(&mut info) }.as_bool() {
        return None;
    }
    let after_injection = info.dwTime.wrapping_sub(LAST_INJECTION_TICK.load(Ordering::Relaxed)) as i32;
    if (0..=INJECTION_SLACK_MS).contains(&after_injection) {
        return None;
    }
    Some(LocalInput { tick: info.dwTime, age_ms: unsafe { GetTickCount() }.wrapping_sub(info.dwTime) })
}

fn key_input(key: WindowsKey, down: bool) -> INPUT {
    let up = if down { KEYBD_EVENT_FLAGS(0) } else { KEYEVENTF_KEYUP };
    match key {
        WindowsKey::Scan { code, extended } => {
            let extended = if extended { KEYEVENTF_EXTENDEDKEY } else { KEYBD_EVENT_FLAGS(0) };
            keyboard(VIRTUAL_KEY(0), code, KEYEVENTF_SCANCODE | extended | up)
        }
        WindowsKey::VirtualKey(code) => keyboard(VIRTUAL_KEY(code), 0, up),
    }
}

fn keyboard(virtual_key: VIRTUAL_KEY, scan: u16, flags: KEYBD_EVENT_FLAGS) -> INPUT {
    INPUT {
        r#type: INPUT_KEYBOARD,
        Anonymous: INPUT_0 {
            ki: KEYBDINPUT { wVk: virtual_key, wScan: scan, dwFlags: flags, time: 0, dwExtraInfo: 0 },
        },
    }
}

/// A key of the keyboard layout and whether Shift goes with it.
struct KeyStroke {
    virtual_key: VIRTUAL_KEY,
    scan: u16,
    shift: bool,
}

/// The key stroke that types `character` with the keyboard layout of the
/// foreground window, alone or with Shift and under the current Caps Lock.
/// Characters that need AltGr or Ctrl, dead keys, and characters outside the
/// layout have none, and neither has anything while no window has the focus,
/// for example on the secure desktop. A line break types as Enter.
fn layout_stroke(character: char) -> Option<KeyStroke> {
    let window = unsafe { GetForegroundWindow() };
    if window.is_invalid() {
        return None;
    }
    let layout = unsafe { GetKeyboardLayout(GetWindowThreadProcessId(window, None)) };
    let character = if character == '\n' { '\r' } else { character };
    let mut unit = [0u16; 2];
    let [unit] = character.encode_utf16(&mut unit) else {
        return None;
    };
    let scanned = unsafe { VkKeyScanExW(*unit, layout) };
    if scanned == -1 {
        return None;
    }
    let virtual_key = VIRTUAL_KEY((scanned & 0xFF) as u16);
    let scan = unsafe { MapVirtualKeyExW(virtual_key.0 as u32, MAPVK_VK_TO_VSC, Some(layout)) } as u16;
    let caps_lock = lock_keys().caps_lock;
    [false, true]
        .into_iter()
        .find(|&shift| types_unit(virtual_key, scan, shift, caps_lock, layout) == Some(*unit))
        .map(|shift| KeyStroke { virtual_key, scan, shift })
}

/// The one UTF-16 unit that a key types with the given Shift and Caps Lock,
/// without touching the keyboard state.
fn types_unit(virtual_key: VIRTUAL_KEY, scan: u16, shift: bool, caps_lock: bool, layout: HKL) -> Option<u16> {
    let mut state = [0u8; 256];
    if shift {
        state[VK_SHIFT.0 as usize] = 0x80;
        state[VK_LSHIFT.0 as usize] = 0x80;
    }
    state[VK_CAPITAL.0 as usize] = u8::from(caps_lock);
    let mut buffer = [0u16; 4];
    let written = unsafe {
        ToUnicodeEx(virtual_key.0 as u32, scan as u32, &state, &mut buffer, TO_UNICODE_KEEP_STATE, Some(layout))
    };
    (written == 1).then_some(buffer[0])
}

fn mouse_input(dx: i32, dy: i32, data: u32, flags: MOUSE_EVENT_FLAGS) -> INPUT {
    INPUT {
        r#type: INPUT_MOUSE,
        Anonymous: INPUT_0 { mi: MOUSEINPUT { dx, dy, mouseData: data, dwFlags: flags, time: 0, dwExtraInfo: 0 } },
    }
}

/// Event flags and `mouseData` of a button record.
fn button_flags(code: u16, down: bool) -> Option<(MOUSE_EVENT_FLAGS, u32)> {
    let flags = match (code, down) {
        (button::LEFT, true) => (MOUSEEVENTF_LEFTDOWN, 0),
        (button::LEFT, false) => (MOUSEEVENTF_LEFTUP, 0),
        (button::RIGHT, true) => (MOUSEEVENTF_RIGHTDOWN, 0),
        (button::RIGHT, false) => (MOUSEEVENTF_RIGHTUP, 0),
        (button::MIDDLE, true) => (MOUSEEVENTF_MIDDLEDOWN, 0),
        (button::MIDDLE, false) => (MOUSEEVENTF_MIDDLEUP, 0),
        (button::BACK, true) => (MOUSEEVENTF_XDOWN, XBUTTON1),
        (button::BACK, false) => (MOUSEEVENTF_XUP, XBUTTON1),
        (button::FORWARD, true) => (MOUSEEVENTF_XDOWN, XBUTTON2),
        (button::FORWARD, false) => (MOUSEEVENTF_XUP, XBUTTON2),
        _ => return None,
    };
    Some(flags)
}
