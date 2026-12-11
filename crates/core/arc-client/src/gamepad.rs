// SPDX-License-Identifier: MPL-2.0

//! Game controllers of the session, design document 11.
//!
//! The client reports its controllers by index. While the host creates
//! virtual controllers and the session owns input, every connected
//! controller arrives at the host, and its latest state goes out on each
//! change and again every 100 ms, so lost records on the unordered gamepad
//! channel cost nothing. The host removes its virtual controllers on its own
//! when the session loses input.
//!
//! The host repeats rumble every 100 ms while a motor runs. Motors that got
//! no feedback for 250 ms stop, so a lost stop record cannot leave a
//! controller shaking.

use std::collections::{BTreeMap, HashMap};
use std::time::{Duration, Instant};

use arc_proto::Message;
use arc_proto::v1::control_message::Body;
use arc_proto::v1::{self, gamepad_message};

use crate::{GamepadFeedback, GamepadInfo, GamepadInput, GamepadKind};

/// How often the latest states go out again.
pub(crate) const REPEAT_PERIOD: Duration = Duration::from_millis(100);
/// How long motors run without new feedback.
const FEEDBACK_TIMEOUT: Duration = Duration::from_millis(250);

/// A message for the host.
#[derive(Debug, PartialEq)]
pub(crate) enum Outgoing {
    Control(Body),
    /// An encoded `GamepadMessage` for the gamepad channel.
    Gamepad(Vec<u8>),
}

struct Pad {
    info: GamepadInfo,
    state: Option<GamepadInput>,
}

#[derive(Default)]
pub(crate) struct Gamepads {
    pads: BTreeMap<u32, Pad>,
    /// The host creates virtual controllers and the session owns input.
    active: bool,
    sequence: u32,
    /// The newest feedback sequence applied per controller.
    feedback_sequences: HashMap<u32, u32>,
    /// When the last feedback with a running motor arrived, per controller.
    running: HashMap<u32, Instant>,
    /// The host's last answer to each controller's arrival. The host answers
    /// again whenever input returns to the session, and only a different
    /// answer reaches the delegate.
    statuses: HashMap<u32, v1::GamepadStatus>,
}

impl Gamepads {
    /// Starts or stops passing controllers to the host. Starting sends every
    /// connected controller with its latest state. Stopping stops the motors,
    /// whose feedback this returns for the delegate.
    pub(crate) fn set_active(&mut self, active: bool) -> (Vec<Outgoing>, Vec<GamepadFeedback>) {
        if active == self.active {
            return (Vec::new(), Vec::new());
        }
        self.active = active;
        if !active {
            self.feedback_sequences.clear();
            let stopped = self.running.drain().map(|(index, _)| stopped(index)).collect();
            return (Vec::new(), stopped);
        }
        let mut outgoing: Vec<Outgoing> = self.pads.values().map(|pad| arrival(&pad.info)).collect();
        outgoing.extend(self.states());
        (outgoing, Vec::new())
    }

    /// A controller connected, or one with the same index changed.
    pub(crate) fn connected(&mut self, info: GamepadInfo) -> Vec<Outgoing> {
        let outgoing = if self.active { vec![arrival(&info)] } else { Vec::new() };
        self.statuses.remove(&info.index);
        self.pads.insert(info.index, Pad { info, state: None });
        outgoing
    }

    /// A controller disconnected. Returns the stop of its motors when they ran.
    pub(crate) fn disconnected(&mut self, index: u32) -> (Vec<Outgoing>, Option<GamepadFeedback>) {
        self.pads.remove(&index);
        self.feedback_sequences.remove(&index);
        self.statuses.remove(&index);
        let outgoing = if self.active {
            vec![Outgoing::Control(Body::GamepadRemoved(v1::GamepadRemoved { index }))]
        } else {
            Vec::new()
        };
        (outgoing, self.running.remove(&index).map(|_| stopped(index)))
    }

    /// A connected controller's new state.
    pub(crate) fn input(&mut self, input: GamepadInput) -> Vec<Outgoing> {
        let Some(pad) = self.pads.get_mut(&input.index) else {
            tracing::debug!(index = input.index, "state of a controller that did not connect");
            return Vec::new();
        };
        pad.state = Some(input.clone());
        if !self.active {
            return Vec::new();
        }
        vec![self.encode(&input)]
    }

    /// The host's answer to an arrival, returned when it differs from the
    /// last answer for the same controller.
    pub(crate) fn status(&mut self, status: v1::GamepadStatus) -> Option<v1::GamepadStatus> {
        let changed = self.statuses.get(&status.index) != Some(&status);
        self.statuses.insert(status.index, status.clone());
        changed.then_some(status)
    }

    /// The repeat tick runs while states go out or motors run.
    pub(crate) fn ticking(&self) -> bool {
        (self.active && self.pads.values().any(|pad| pad.state.is_some())) || !self.running.is_empty()
    }

    /// Every 100 ms: the latest states again, and the stop of motors whose feedback ended.
    pub(crate) fn tick(&mut self, now: Instant) -> (Vec<Outgoing>, Vec<GamepadFeedback>) {
        let expired: Vec<u32> = self
            .running
            .iter()
            .filter(|(_, since)| now.duration_since(**since) >= FEEDBACK_TIMEOUT)
            .map(|(index, _)| *index)
            .collect();
        for index in &expired {
            self.running.remove(index);
        }
        let outgoing = if self.active { self.states() } else { Vec::new() };
        (outgoing, expired.into_iter().map(stopped).collect())
    }

    /// Feedback from the host for the delegate, None when it is older than
    /// feedback already applied or names no connected controller.
    pub(crate) fn feedback(&mut self, data: &[u8], now: Instant) -> anyhow::Result<Option<GamepadFeedback>> {
        let message = v1::GamepadMessage::decode(data)?;
        let Some(gamepad_message::Body::Feedback(feedback)) = message.body else {
            tracing::debug!("the host sent a controller state");
            return Ok(None);
        };
        if !self.active || !self.pads.contains_key(&feedback.index) {
            return Ok(None);
        }
        let newer = self
            .feedback_sequences
            .get(&feedback.index)
            .is_none_or(|&newest| (feedback.sequence.wrapping_sub(newest) as i32) > 0);
        if !newer {
            return Ok(None);
        }
        self.feedback_sequences.insert(feedback.index, feedback.sequence);
        let feedback = GamepadFeedback {
            index: feedback.index,
            low_frequency: clamp_u16(feedback.low_frequency),
            high_frequency: clamp_u16(feedback.high_frequency),
            left_trigger: clamp_u16(feedback.left_trigger),
            right_trigger: clamp_u16(feedback.right_trigger),
            light: feedback.light,
        };
        let motors = [feedback.low_frequency, feedback.high_frequency, feedback.left_trigger, feedback.right_trigger];
        if motors.iter().any(|&strength| strength > 0) {
            self.running.insert(feedback.index, now);
        } else {
            self.running.remove(&feedback.index);
        }
        Ok(Some(feedback))
    }

    fn states(&mut self) -> Vec<Outgoing> {
        let states: Vec<GamepadInput> = self.pads.values().filter_map(|pad| pad.state.clone()).collect();
        states.iter().map(|state| self.encode(state)).collect()
    }

    fn encode(&mut self, input: &GamepadInput) -> Outgoing {
        self.sequence = self.sequence.wrapping_add(1);
        let state = v1::GamepadState {
            index: input.index,
            sequence: self.sequence,
            buttons: input.buttons,
            left_x: input.left_x.into(),
            left_y: input.left_y.into(),
            right_x: input.right_x.into(),
            right_y: input.right_y.into(),
            left_trigger: input.left_trigger.into(),
            right_trigger: input.right_trigger.into(),
            motion: input.motion.map(|motion| v1::GamepadMotion {
                gyro_x: motion.gyro_x,
                gyro_y: motion.gyro_y,
                gyro_z: motion.gyro_z,
                accel_x: motion.accel_x,
                accel_y: motion.accel_y,
                accel_z: motion.accel_z,
            }),
            touches: input
                .touches
                .iter()
                .take(2)
                .map(|touch| v1::GamepadTouch { finger: touch.finger.into(), x: touch.x.into(), y: touch.y.into() })
                .collect(),
        };
        let message = v1::GamepadMessage { body: Some(gamepad_message::Body::State(state)) };
        Outgoing::Gamepad(message.encode_to_vec())
    }
}

fn arrival(info: &GamepadInfo) -> Outgoing {
    Outgoing::Control(Body::GamepadArrived(v1::GamepadArrived {
        index: info.index,
        kind: proto_kind(info.kind) as i32,
        name: info.name.clone(),
        motion: info.motion,
        touchpad: info.touchpad,
        rumble: info.rumble,
        trigger_rumble: info.trigger_rumble,
        light: info.light,
    }))
}

/// Feedback that stops every motor and leaves the light as it is.
fn stopped(index: u32) -> GamepadFeedback {
    GamepadFeedback { index, low_frequency: 0, high_frequency: 0, left_trigger: 0, right_trigger: 0, light: None }
}

fn clamp_u16(value: u32) -> u16 {
    value.min(u16::MAX.into()) as u16
}

fn proto_kind(kind: GamepadKind) -> v1::GamepadKind {
    match kind {
        GamepadKind::Generic => v1::GamepadKind::Generic,
        GamepadKind::Xbox => v1::GamepadKind::Xbox,
        GamepadKind::PlayStation => v1::GamepadKind::Playstation,
        GamepadKind::Nintendo => v1::GamepadKind::Nintendo,
    }
}

pub(crate) fn gamepad_kind(kind: i32) -> GamepadKind {
    match v1::GamepadKind::try_from(kind) {
        Ok(v1::GamepadKind::Xbox) => GamepadKind::Xbox,
        Ok(v1::GamepadKind::Playstation) => GamepadKind::PlayStation,
        Ok(v1::GamepadKind::Nintendo) => GamepadKind::Nintendo,
        Ok(v1::GamepadKind::Generic) | Err(_) => GamepadKind::Generic,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn info(index: u32) -> GamepadInfo {
        GamepadInfo {
            index,
            kind: GamepadKind::Xbox,
            name: "Controller".into(),
            motion: false,
            touchpad: false,
            rumble: true,
            trigger_rumble: false,
            light: false,
        }
    }

    fn input(index: u32, buttons: u32) -> GamepadInput {
        GamepadInput {
            index,
            buttons,
            left_x: 0,
            left_y: 0,
            right_x: 0,
            right_y: 0,
            left_trigger: 0,
            right_trigger: 0,
            motion: None,
            touches: Vec::new(),
        }
    }

    fn feedback(index: u32, sequence: u32, low_frequency: u32) -> Vec<u8> {
        let feedback = v1::GamepadFeedback { index, sequence, low_frequency, ..Default::default() };
        v1::GamepadMessage { body: Some(gamepad_message::Body::Feedback(feedback)) }.encode_to_vec()
    }

    fn state(outgoing: &Outgoing) -> v1::GamepadState {
        let Outgoing::Gamepad(data) = outgoing else { panic!("not a state: {outgoing:?}") };
        match v1::GamepadMessage::decode(data.as_slice()).unwrap().body {
            Some(gamepad_message::Body::State(state)) => state,
            other => panic!("not a state: {other:?}"),
        }
    }

    #[test]
    fn controllers_arrive_with_their_state_when_input_is_gained() {
        let mut pads = Gamepads::default();
        assert!(pads.connected(info(0)).is_empty());
        assert!(pads.input(input(0, 1)).is_empty());
        let (outgoing, _) = pads.set_active(true);
        assert!(matches!(&outgoing[0], Outgoing::Control(Body::GamepadArrived(arrived)) if arrived.index == 0));
        assert_eq!(state(&outgoing[1]).buttons, 1);
        let next = pads.input(input(0, 3));
        assert_eq!(state(&next[0]).sequence, state(&outgoing[1]).sequence + 1);
        assert!(pads.ticking());
        let (repeated, _) = pads.tick(Instant::now());
        assert_eq!(state(&repeated[0]).buttons, 3);
    }

    #[test]
    fn old_feedback_is_dropped_and_motors_stop_without_feedback() {
        let mut pads = Gamepads::default();
        pads.connected(info(0));
        pads.set_active(true);
        let start = Instant::now();
        assert_eq!(pads.feedback(&feedback(0, 5, 40000), start).unwrap().unwrap().low_frequency, 40000);
        assert!(pads.feedback(&feedback(0, 4, 0), start).unwrap().is_none());
        assert!(pads.ticking());
        let (_, stopped) = pads.tick(start + Duration::from_millis(100));
        assert!(stopped.is_empty());
        let (_, stopped) = pads.tick(start + FEEDBACK_TIMEOUT);
        assert_eq!(stopped.len(), 1);
        assert_eq!(stopped[0].low_frequency, 0);
    }

    #[test]
    fn losing_input_stops_the_motors() {
        let mut pads = Gamepads::default();
        pads.connected(info(1));
        pads.set_active(true);
        pads.feedback(&feedback(1, 1, 100), Instant::now()).unwrap();
        let (outgoing, stopped) = pads.set_active(false);
        assert!(outgoing.is_empty());
        assert_eq!(stopped[0].index, 1);
        assert!(pads.input(input(1, 1)).is_empty());
    }

    #[test]
    fn the_same_answer_after_input_returns_is_reported_once() {
        let mut pads = Gamepads::default();
        pads.connected(info(1));
        let attached = v1::GamepadStatus { index: 1, attached: true, ..Default::default() };
        assert!(pads.status(attached.clone()).is_some());
        pads.set_active(false);
        pads.set_active(true);
        assert!(pads.status(attached.clone()).is_none());
        let refused =
            v1::GamepadStatus { index: 1, attached: false, message: "no driver".into(), ..Default::default() };
        assert!(pads.status(refused).is_some());
        pads.disconnected(1);
        pads.connected(info(1));
        assert!(pads.status(attached).is_some());
    }
}
