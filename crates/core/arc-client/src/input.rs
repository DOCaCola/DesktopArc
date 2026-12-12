// SPDX-License-Identifier: MPL-2.0

//! Input records from client events, design document 05.

use arc_proto::channel::Channel;
use arc_proto::input::{InputKind, InputRecord, RECORD_LEN, pen};

use crate::{PenSample, TouchContact};

/// HID usages of the eight modifier keys, Left Ctrl to Right GUI, whose
/// order matches the bits of the Modifiers field.
const MODIFIER_USAGES: std::ops::RangeInclusive<u16> = 0xE0..=0xE7;

#[derive(Clone, Debug, PartialEq, Eq)]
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
    /// A pen in range of the tablet, design document 17.
    Pen(PenSample),
    PenLeave {
        display: u32,
    },
    /// Every finger on a touch screen, design document 17.
    Touch(Vec<TouchContact>),
    ReleaseAll,
}

/// Builds records with the held modifiers and buttons and a sequence number
/// per channel. Pointer moves go on the unreliable pointer channel, every
/// other record on the reliable input channel, and pens on the pen channel,
/// whose records carry the pen's state in place of the mouse buttons.
/// A touch frame is one message on the pen channel with a record for each
/// finger and a frame record at the end.
/// Relative moves carry running totals per capture epoch, so the host
/// recovers the motion of lost records.
#[derive(Default)]
pub(crate) struct InputEncoder {
    modifiers: u16,
    buttons: u16,
    input_sequence: u32,
    pointer_sequence: u32,
    pen_sequence: u32,
    /// Counts captures. A relative move after an absolute one starts the next.
    capture_epoch: u16,
    /// Running X and Y totals of the current capture, wrapping at 16 bits.
    /// None while the client sends absolute positions.
    relative_totals: Option<(u16, u16)>,
}

impl InputEncoder {
    /// Encodes an event as one message of one or more records.
    pub fn encode(&mut self, event: InputEvent) -> (Channel, Vec<u8>) {
        let (channel, records) = match event {
            InputEvent::Key { usage, down } => {
                if MODIFIER_USAGES.contains(&usage) {
                    self.modifiers = toggled(self.modifiers, 1 << (usage - MODIFIER_USAGES.start()), down);
                }
                let kind = if down { InputKind::KeyDown } else { InputKind::KeyUp };
                (Channel::Input, vec![InputRecord { code: usage, ..blank(kind) }])
            }
            InputEvent::Pointer { display, x, y } => {
                self.relative_totals = None;
                (Channel::Pointer, vec![InputRecord { display: display as u8, x, y, ..blank(InputKind::PointerMove) }])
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
                (Channel::Pointer, vec![record])
            }
            InputEvent::Button { display, button, down, x, y } => {
                if let Some(bit) = button.checked_sub(1).and_then(|shift| 1u16.checked_shl(shift.into())) {
                    self.buttons = toggled(self.buttons, bit, down);
                }
                let kind = if down { InputKind::ButtonDown } else { InputKind::ButtonUp };
                (Channel::Input, vec![InputRecord { display: display as u8, code: button, x, y, ..blank(kind) }])
            }
            InputEvent::Wheel { display, axis, delta } => (
                Channel::Input,
                vec![InputRecord { display: display as u8, code: axis, value: delta, ..blank(InputKind::Wheel) }],
            ),
            InputEvent::Text { scalar } => {
                (Channel::Input, vec![InputRecord { value: scalar as i32, ..blank(InputKind::Text) }])
            }
            InputEvent::Pen(sample) => {
                let bits = [
                    (sample.touching, pen::TOUCHING),
                    (sample.barrel, pen::BARREL),
                    (sample.inverted, pen::INVERTED),
                    (sample.inverted && sample.touching, pen::ERASING),
                ];
                let record = InputRecord {
                    display: sample.display as u8,
                    code: sample.pressure.min(pen::MAX_PRESSURE),
                    value: pen::pack_value(sample.tilt_x, sample.tilt_y, sample.rotation),
                    x: sample.x,
                    y: sample.y,
                    ..blank(InputKind::Pen)
                };
                let state = bits.into_iter().filter(|(set, _)| *set).fold(0, |state, (_, bit)| state | bit);
                (Channel::Pen, vec![InputRecord { buttons: state, ..record }])
            }
            InputEvent::PenLeave { display } => {
                (Channel::Pen, vec![InputRecord { display: display as u8, ..blank(InputKind::PenLeave) }])
            }
            InputEvent::Touch(contacts) => {
                let fingers = contacts.into_iter().map(|contact| InputRecord {
                    display: contact.display as u8,
                    code: contact.id.into(),
                    x: contact.x,
                    y: contact.y,
                    ..blank(InputKind::Touch)
                });
                (Channel::Pen, fingers.chain([blank(InputKind::TouchFrame)]).collect())
            }
            InputEvent::ReleaseAll => {
                self.modifiers = 0;
                self.buttons = 0;
                (Channel::Input, vec![blank(InputKind::ReleaseAll)])
            }
        };
        let mut message = Vec::with_capacity(records.len() * RECORD_LEN);
        for mut record in records {
            record.modifiers = self.modifiers;
            if channel != Channel::Pen {
                record.buttons = self.buttons;
            }
            let sequence = match channel {
                Channel::Pointer => &mut self.pointer_sequence,
                Channel::Pen => &mut self.pen_sequence,
                _ => &mut self.input_sequence,
            };
            *sequence = sequence.wrapping_add(1);
            record.sequence = *sequence;
            message.extend_from_slice(&record.encode());
        }
        (channel, message)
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

    /// The one record of a message.
    fn decode(message: Vec<u8>) -> InputRecord {
        let records = InputRecord::decode_all(&message).unwrap();
        assert_eq!(records.len(), 1);
        records[0]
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

    #[test]
    fn pen_records_carry_the_pen_state_and_their_own_sequence() {
        let mut encoder = InputEncoder::default();
        encoder.encode(InputEvent::Button { display: 0, button: 1, down: true, x: 10, y: 20 });
        let sample = PenSample {
            display: 1,
            x: 300,
            y: 400,
            pressure: 2000,
            tilt_x: -30,
            tilt_y: 45,
            rotation: 270,
            touching: true,
            barrel: false,
            inverted: true,
        };
        let (channel, bytes) = encoder.encode(InputEvent::Pen(sample));
        let record = decode(bytes);
        assert_eq!(channel, Channel::Pen);
        assert_eq!((record.kind, record.display, record.x, record.y), (InputKind::Pen, 1, 300, 400));
        assert_eq!(record.code, pen::MAX_PRESSURE);
        assert_eq!(pen::unpack_value(record.value), (-30, 45, 270));
        assert_eq!(record.buttons, pen::TOUCHING | pen::INVERTED | pen::ERASING);
        assert_eq!(record.sequence, 1);

        let (channel, bytes) = encoder.encode(InputEvent::PenLeave { display: 1 });
        let record = decode(bytes);
        assert_eq!((channel, record.kind, record.buttons, record.sequence), (Channel::Pen, InputKind::PenLeave, 0, 2));
    }

    #[test]
    fn touch_frames_list_every_finger_and_end_with_a_frame_record() {
        let mut encoder = InputEncoder::default();
        let contacts = vec![
            TouchContact { id: 0, display: 1, x: 100, y: 200 },
            TouchContact { id: 3, display: 1, x: 300, y: 400 },
        ];
        let (channel, message) = encoder.encode(InputEvent::Touch(contacts));
        let records = InputRecord::decode_all(&message).unwrap();
        let fields: Vec<_> =
            records.iter().map(|record| (record.kind, record.display, record.code, record.x, record.y)).collect();
        assert_eq!(channel, Channel::Pen);
        assert_eq!(
            fields,
            [
                (InputKind::Touch, 1, 0, 100, 200),
                (InputKind::Touch, 1, 3, 300, 400),
                (InputKind::TouchFrame, 0, 0, 0, 0)
            ]
        );
        assert_eq!(records.iter().map(|record| record.sequence).collect::<Vec<_>>(), [1, 2, 3]);

        let (_, message) = encoder.encode(InputEvent::Touch(Vec::new()));
        let record = decode(message);
        assert_eq!((record.kind, record.sequence), (InputKind::TouchFrame, 4));
    }
}
