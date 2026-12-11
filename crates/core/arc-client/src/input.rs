// SPDX-License-Identifier: MPL-2.0

//! Input records from client events, design document 05.

use arc_proto::channel::Channel;
use arc_proto::input::{InputKind, InputRecord, RECORD_LEN};

/// HID usages of the eight modifier keys, Left Ctrl to Right GUI, whose
/// order matches the bits of the Modifiers field.
const MODIFIER_USAGES: std::ops::RangeInclusive<u16> = 0xE0..=0xE7;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum InputEvent {
    Key {
        usage: u16,
        down: bool,
    },
    Pointer {
        display: u32,
        x: u16,
        y: u16,
    },
    /// Unaccelerated mouse counts while the client captures the mouse.
    RelativeMove {
        display: u32,
        dx: i32,
        dy: i32,
    },
    Button {
        display: u32,
        button: u16,
        down: bool,
        x: u16,
        y: u16,
    },
    Wheel {
        display: u32,
        axis: u16,
        delta: i32,
    },
    /// One Unicode scalar, typed past the host's keyboard layout.
    Text {
        scalar: u32,
    },
    ReleaseAll,
}

/// Builds records with the held modifiers and buttons and a sequence number
/// per channel. Pointer moves go on the unreliable pointer channel, every
/// other record on the reliable input channel. Relative moves carry running
/// totals per capture epoch, so the host recovers the motion of lost records.
#[derive(Default)]
pub(crate) struct InputEncoder {
    modifiers: u16,
    buttons: u16,
    input_sequence: u32,
    pointer_sequence: u32,
    /// Counts captures. A relative move after an absolute one starts the next.
    capture_epoch: u16,
    /// Running X and Y totals of the current capture, wrapping at 16 bits.
    /// None while the client sends absolute positions.
    relative_totals: Option<(u16, u16)>,
}

impl InputEncoder {
    pub fn encode(&mut self, event: InputEvent) -> (Channel, [u8; RECORD_LEN]) {
        let (channel, mut record) = match event {
            InputEvent::Key { usage, down } => {
                if MODIFIER_USAGES.contains(&usage) {
                    self.modifiers = toggled(self.modifiers, 1 << (usage - MODIFIER_USAGES.start()), down);
                }
                let kind = if down { InputKind::KeyDown } else { InputKind::KeyUp };
                (Channel::Input, InputRecord { code: usage, ..blank(kind) })
            }
            InputEvent::Pointer { display, x, y } => {
                self.relative_totals = None;
                (Channel::Pointer, InputRecord { display: display as u8, x, y, ..blank(InputKind::PointerMove) })
            }
            InputEvent::RelativeMove { display, dx, dy } => {
                let (total_x, total_y) = match self.relative_totals {
                    Some(totals) => totals,
                    None => {
                        self.capture_epoch = self.capture_epoch.wrapping_add(1);
                        (0, 0)
                    }
                };
                let totals = (total_x.wrapping_add(dx as u16), total_y.wrapping_add(dy as u16));
                self.relative_totals = Some(totals);
                let record = InputRecord {
                    display: display as u8,
                    code: self.capture_epoch,
                    x: totals.0,
                    y: totals.1,
                    ..blank(InputKind::RelativeMove)
                };
                (Channel::Pointer, record)
            }
            InputEvent::Button { display, button, down, x, y } => {
                if let Some(bit) = button.checked_sub(1).and_then(|shift| 1u16.checked_shl(shift.into())) {
                    self.buttons = toggled(self.buttons, bit, down);
                }
                let kind = if down { InputKind::ButtonDown } else { InputKind::ButtonUp };
                (Channel::Input, InputRecord { display: display as u8, code: button, x, y, ..blank(kind) })
            }
            InputEvent::Wheel { display, axis, delta } => (
                Channel::Input,
                InputRecord { display: display as u8, code: axis, value: delta, ..blank(InputKind::Wheel) },
            ),
            InputEvent::Text { scalar } => {
                (Channel::Input, InputRecord { value: scalar as i32, ..blank(InputKind::Text) })
            }
            InputEvent::ReleaseAll => {
                self.modifiers = 0;
                self.buttons = 0;
                (Channel::Input, blank(InputKind::ReleaseAll))
            }
        };
        record.modifiers = self.modifiers;
        record.buttons = self.buttons;
        let sequence = if channel == Channel::Pointer { &mut self.pointer_sequence } else { &mut self.input_sequence };
        *sequence = sequence.wrapping_add(1);
        record.sequence = *sequence;
        (channel, record.encode())
    }
}

fn toggled(bits: u16, bit: u16, set: bool) -> u16 {
    if set { bits | bit } else { bits & !bit }
}

fn blank(kind: InputKind) -> InputRecord {
    InputRecord { kind, display: 0, code: 0, value: 0, x: 0, y: 0, buttons: 0, modifiers: 0, sequence: 0 }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn decode(bytes: [u8; RECORD_LEN]) -> InputRecord {
        InputRecord::decode(&bytes).unwrap()
    }

    #[test]
    fn modifiers_and_buttons_stay_set_until_released() {
        let mut encoder = InputEncoder::default();
        encoder.encode(InputEvent::Key { usage: 0xE1, down: true });
        encoder.encode(InputEvent::Button { display: 0, button: 1, down: true, x: 10, y: 20 });
        let (channel, bytes) = encoder.encode(InputEvent::Key { usage: 0x04, down: true });
        let record = decode(bytes);
        assert_eq!(channel, Channel::Input);
        assert_eq!(record.modifiers, arc_proto::input::modifier::LEFT_SHIFT);
        assert_eq!(record.buttons, 1);
        assert_eq!(record.sequence, 3);

        let (_, bytes) = encoder.encode(InputEvent::ReleaseAll);
        let record = decode(bytes);
        assert_eq!((record.kind, record.modifiers, record.buttons), (InputKind::ReleaseAll, 0, 0));
    }

    #[test]
    fn pointer_moves_count_their_own_sequence() {
        let mut encoder = InputEncoder::default();
        encoder.encode(InputEvent::Key { usage: 0x04, down: true });
        let (channel, bytes) = encoder.encode(InputEvent::Pointer { display: 1, x: 100, y: 200 });
        let record = decode(bytes);
        assert_eq!(channel, Channel::Pointer);
        assert_eq!((record.display, record.x, record.y, record.sequence), (1, 100, 200, 1));
    }

    #[test]
    fn relative_moves_carry_running_totals_and_a_new_epoch_per_capture() {
        let mut encoder = InputEncoder::default();
        encoder.encode(InputEvent::RelativeMove { display: 0, dx: 5, dy: -3 });
        let (channel, bytes) = encoder.encode(InputEvent::RelativeMove { display: 0, dx: 2, dy: -1 });
        let record = decode(bytes);
        assert_eq!(channel, Channel::Pointer);
        assert_eq!((record.kind, record.code, record.x, record.y), (InputKind::RelativeMove, 1, 7, (-4i16) as u16));

        encoder.encode(InputEvent::Pointer { display: 0, x: 10, y: 10 });
        let (_, bytes) = encoder.encode(InputEvent::RelativeMove { display: 0, dx: 1, dy: 1 });
        let record = decode(bytes);
        assert_eq!((record.code, record.x, record.y), (2, 1, 1));
    }
}
