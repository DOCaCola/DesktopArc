// SPDX-License-Identifier: MPL-2.0

//! Virtual game controllers through an installed ViGEmBus driver, design document 11.
//!
//! Each client controller becomes a virtual wired Xbox 360 controller,
//! which games see through XInput and the other Windows game APIs. The
//! driver reports the grip motors that a game sets, and the host sends them
//! to the client as GamepadFeedback. Xbox 360 controllers have no trigger
//! motors, light bar, motion sensors, or touchpad, so those parts of a
//! client controller stay on the client.

use std::sync::Arc;
use std::time::{Duration, Instant};

use arc_proto::gamepad as button;
use arc_proto::v1::{GamepadFeedback, GamepadState};
use arc_session::MAX_GAMEPADS;
use crossbeam_channel::Sender;
use vigem_client::{Client, TargetId, XButtons, XGamepad, Xbox360Wired};

/// How often the host repeats feedback while a motor runs, design document 11.
pub const FEEDBACK_REPEAT: Duration = Duration::from_millis(100);

/// The grip motors a game set on a virtual controller, from the driver's notification thread.
pub struct Motors {
    pub index: u32,
    /// The attachment the report belongs to, so a late report of an
    /// unplugged controller does not reach its successor at the same index.
    attachment: u64,
    pub large: u8,
    pub small: u8,
}

struct Pad {
    target: Xbox360Wired<Arc<Client>>,
    attachment: u64,
    /// The sequence of the newest state the controller applied.
    sequence: Option<u32>,
    /// The report the controller shows.
    report: XGamepad,
    /// The last motors the game set, 0 to 65535.
    motors: (u32, u32),
}

pub struct Gamepads {
    client: Arc<Client>,
    pads: [Option<Pad>; MAX_GAMEPADS as usize],
    motors: Sender<Motors>,
    /// Counts the attached controllers.
    attachments: u64,
    /// Counts the feedback records, wrapping at 2^32.
    feedback_sequence: u32,
    /// When feedback goes out again, while a motor runs.
    repeat_at: Option<Instant>,
}

impl Gamepads {
    /// Connects to ViGEmBus. Fails when the driver is not installed.
    pub fn connect(motors: Sender<Motors>) -> Result<Gamepads, vigem_client::Error> {
        Ok(Gamepads {
            client: Arc::new(Client::connect()?),
            pads: Default::default(),
            motors,
            attachments: 0,
            feedback_sequence: 0,
            repeat_at: None,
        })
    }

    /// Plugs in a virtual controller for the client controller at this index,
    /// in place of an earlier one at the same index.
    pub fn attach(&mut self, index: u32) -> Result<(), vigem_client::Error> {
        self.remove(index);
        let mut target = Xbox360Wired::new(self.client.clone(), TargetId::XBOX360_WIRED);
        target.plugin()?;
        target.wait_ready()?;
        // Until its first update the virtual pad reports its sticks off
        // center, so it starts from the neutral report that `apply` compares
        // new states against.
        let report = XGamepad::default();
        target.update(&report)?;
        self.attachments += 1;
        let attachment = self.attachments;
        let motors = self.motors.clone();
        // The thread ends when the target unplugs, which aborts its request.
        target.request_notification()?.spawn_thread(move |_, notification| {
            let _ = motors.send(Motors {
                index,
                attachment,
                large: notification.large_motor,
                small: notification.small_motor,
            });
        });
        self.pads[index as usize] = Some(Pad { target, attachment, sequence: None, report, motors: (0, 0) });
        Ok(())
    }

    /// Unplugs the virtual controller at this index.
    pub fn remove(&mut self, index: u32) {
        if let Some(mut pad) = self.pads[index as usize].take()
            && let Err(error) = pad.target.unplug()
        {
            tracing::warn!(%error, index, "virtual controller did not unplug");
        }
        self.update_repeat();
    }

    pub fn remove_all(&mut self) {
        for index in 0..MAX_GAMEPADS {
            self.remove(index);
        }
    }

    /// Applies a client controller's state unless a newer one came first.
    /// Returns whether the controller's report changed, which counts as
    /// input for the idle timeout. The client repeats unchanged states.
    pub fn apply(&mut self, state: &GamepadState) -> bool {
        let Some(pad) = self.pads.get_mut(state.index as usize).and_then(Option::as_mut) else {
            return false;
        };
        if pad.sequence.is_some_and(|newest| state.sequence.wrapping_sub(newest) as i32 <= 0) {
            return false;
        }
        pad.sequence = Some(state.sequence);
        let report = xbox_gamepad(state);
        if report == pad.report {
            return false;
        }
        pad.report = report;
        if let Err(error) = pad.target.update(&report) {
            tracing::debug!(%error, index = state.index, "virtual controller update failed");
        }
        true
    }

    /// Records the motors a game set and returns the feedback for the client.
    pub fn motors_changed(&mut self, motors: &Motors) -> Option<GamepadFeedback> {
        let pad = self.pads[motors.index as usize].as_mut().filter(|pad| pad.attachment == motors.attachment)?;
        // The driver reports 0 to 255, and the protocol carries 0 to 65535.
        pad.motors = (u32::from(motors.large) * 257, u32::from(motors.small) * 257);
        self.update_repeat();
        Some(self.feedback(motors.index))
    }

    /// When feedback goes out again, while a motor runs.
    pub fn repeat_at(&self) -> Option<Instant> {
        self.repeat_at
    }

    /// The feedback of every controller whose motors run, to send again.
    pub fn repeat(&mut self) -> Vec<GamepadFeedback> {
        let running: Vec<u32> = (0..MAX_GAMEPADS)
            .filter(|&index| self.pads[index as usize].as_ref().is_some_and(|pad| pad.motors != (0, 0)))
            .collect();
        self.update_repeat();
        running.into_iter().map(|index| self.feedback(index)).collect()
    }

    fn feedback(&mut self, index: u32) -> GamepadFeedback {
        let (low_frequency, high_frequency) = self.pads[index as usize].as_ref().map_or((0, 0), |pad| pad.motors);
        self.feedback_sequence = self.feedback_sequence.wrapping_add(1);
        GamepadFeedback {
            index,
            sequence: self.feedback_sequence,
            low_frequency,
            high_frequency,
            left_trigger: 0,
            right_trigger: 0,
            light: None,
        }
    }

    fn update_repeat(&mut self) {
        let running = self.pads.iter().flatten().any(|pad| pad.motors != (0, 0));
        self.repeat_at = running.then(|| Instant::now() + FEEDBACK_REPEAT);
    }
}

/// The client controller's state as an Xbox 360 report. Buttons that an
/// Xbox 360 controller lacks, such as paddles and the touchpad, stay unused.
fn xbox_gamepad(state: &GamepadState) -> XGamepad {
    const BUTTONS: [(u32, u16); 15] = [
        (button::SOUTH, XButtons::A),
        (button::EAST, XButtons::B),
        (button::WEST, XButtons::X),
        (button::NORTH, XButtons::Y),
        (button::BACK, XButtons::BACK),
        (button::GUIDE, XButtons::GUIDE),
        (button::START, XButtons::START),
        (button::LEFT_STICK, XButtons::LTHUMB),
        (button::RIGHT_STICK, XButtons::RTHUMB),
        (button::LEFT_SHOULDER, XButtons::LB),
        (button::RIGHT_SHOULDER, XButtons::RB),
        (button::DPAD_UP, XButtons::UP),
        (button::DPAD_DOWN, XButtons::DOWN),
        (button::DPAD_LEFT, XButtons::LEFT),
        (button::DPAD_RIGHT, XButtons::RIGHT),
    ];
    let buttons = BUTTONS.iter().filter(|(bit, _)| state.buttons & bit != 0).fold(0, |raw, (_, xbox)| raw | xbox);
    XGamepad {
        buttons: XButtons { raw: buttons },
        // The protocol's triggers run from 0 to 65535, and XInput's from 0 to 255.
        left_trigger: (state.left_trigger.min(65535) >> 8) as u8,
        right_trigger: (state.right_trigger.min(65535) >> 8) as u8,
        thumb_lx: stick(state.left_x),
        thumb_ly: stick(state.left_y),
        thumb_rx: stick(state.right_x),
        thumb_ry: stick(state.right_y),
    }
}

/// A stick axis, which the protocol and XInput both count from -32768 to 32767 with up positive.
fn stick(value: i32) -> i16 {
    value.clamp(i16::MIN.into(), i16::MAX.into()) as i16
}
