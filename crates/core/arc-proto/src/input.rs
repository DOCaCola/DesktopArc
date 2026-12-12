// SPDX-License-Identifier: MPL-2.0

//! Fixed 20-byte big-endian input records, design document 05.
//!
//! | Offset | Size | Field     |
//! | ------ | ---- | --------- |
//! | 0      | 1    | Type      |
//! | 1      | 1    | Display   |
//! | 2      | 2    | Code      |
//! | 4      | 4    | Value     |
//! | 8      | 2    | X         |
//! | 10     | 2    | Y         |
//! | 12     | 2    | Buttons   |
//! | 14     | 2    | Modifiers |
//! | 16     | 4    | Sequence  |

pub const RECORD_LEN: usize = 20;

/// Event type of an input record.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u8)]
pub enum InputKind {
    KeyDown = 1,
    KeyUp = 2,
    PointerMove = 3,
    ButtonDown = 4,
    ButtonUp = 5,
    Wheel = 6,
    ReleaseAll = 7,
    Text = 8,
    RelativeMove = 9,
    /// A pen in range of the tablet, hovering or touching, design document 17.
    Pen = 10,
    /// The pen left the range of the tablet.
    PenLeave = 11,
    /// One finger of a touch frame, design document 17.
    Touch = 12,
    /// Ends a touch frame, which lists every finger on the screen.
    TouchFrame = 13,
}

impl TryFrom<u8> for InputKind {
    type Error = InputError;

    fn try_from(value: u8) -> Result<Self, Self::Error> {
        Ok(match value {
            1 => InputKind::KeyDown,
            2 => InputKind::KeyUp,
            3 => InputKind::PointerMove,
            4 => InputKind::ButtonDown,
            5 => InputKind::ButtonUp,
            6 => InputKind::Wheel,
            7 => InputKind::ReleaseAll,
            8 => InputKind::Text,
            9 => InputKind::RelativeMove,
            10 => InputKind::Pen,
            11 => InputKind::PenLeave,
            12 => InputKind::Touch,
            13 => InputKind::TouchFrame,
            other => return Err(InputError::UnknownKind(other)),
        })
    }
}

/// Mouse buttons carried in the Code field of button records.
pub mod button {
    pub const LEFT: u16 = 1;
    pub const RIGHT: u16 = 2;
    pub const MIDDLE: u16 = 3;
    pub const BACK: u16 = 4;
    pub const FORWARD: u16 = 5;
}

/// Wheel axes carried in the Code field of wheel records.
pub mod wheel_axis {
    pub const VERTICAL: u16 = 0;
    pub const HORIZONTAL: u16 = 1;
}

/// One wheel notch.
pub const WHEEL_NOTCH: i32 = 120;

/// Pen records, design document 17. The Code field holds the pressure, the
/// Value field the tilt and rotation, and the Buttons field these bits.
pub mod pen {
    /// The tip touches the tablet.
    pub const TOUCHING: u16 = 1 << 0;
    /// A barrel button is down.
    pub const BARREL: u16 = 1 << 1;
    /// The eraser end points at the tablet.
    pub const INVERTED: u16 = 1 << 2;
    /// The eraser touches the tablet.
    pub const ERASING: u16 = 1 << 3;
    /// The pressure of the hardest press.
    pub const MAX_PRESSURE: u16 = 1024;

    /// Packs the tilt along X and Y in degrees from -90 to 90 and the
    /// clockwise rotation in degrees from 0 to 359 into the Value field.
    pub fn pack_value(tilt_x: i8, tilt_y: i8, rotation: u16) -> i32 {
        i32::from_be_bytes([tilt_x as u8, tilt_y as u8, (rotation >> 8) as u8, rotation as u8])
    }

    /// The tilt along X and Y and the rotation from the Value field.
    pub fn unpack_value(value: i32) -> (i8, i8, u16) {
        let [tilt_x, tilt_y, rotation_high, rotation_low] = value.to_be_bytes();
        (tilt_x as i8, tilt_y as i8, u16::from_be_bytes([rotation_high, rotation_low]))
    }
}

/// Touch records, design document 17. The Code field of a touch record
/// holds the finger's contact id.
pub mod touch {
    /// Fingers a frame carries at most, with contact ids from 0 to 9.
    pub const MAX_CONTACTS: u16 = 10;
}

/// Bits of the Modifiers field.
pub mod modifier {
    pub const LEFT_CTRL: u16 = 1 << 0;
    pub const LEFT_SHIFT: u16 = 1 << 1;
    pub const LEFT_ALT: u16 = 1 << 2;
    pub const LEFT_GUI: u16 = 1 << 3;
    pub const RIGHT_CTRL: u16 = 1 << 4;
    pub const RIGHT_SHIFT: u16 = 1 << 5;
    pub const RIGHT_ALT: u16 = 1 << 6;
    pub const RIGHT_GUI: u16 = 1 << 7;
}

#[derive(Debug, PartialEq, Eq, thiserror::Error)]
pub enum InputError {
    #[error("unknown input record type {0}")]
    UnknownKind(u8),
    #[error("input message of {0} bytes is not a whole number of records")]
    BadLength(usize),
}

/// One input record.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct InputRecord {
    pub kind: InputKind,
    pub display: u8,
    /// HID usage, button number, wheel axis, capture epoch of relative
    /// motion, pen pressure, or contact id of a finger.
    pub code: u16,
    /// Signed wheel delta or Unicode scalar.
    pub value: i32,
    /// 0 to 65535 across the display, or the running X total of relative motion.
    pub x: u16,
    /// 0 to 65535 down the display, or the running Y total of relative motion.
    pub y: u16,
    pub buttons: u16,
    pub modifiers: u16,
    pub sequence: u32,
}

impl InputRecord {
    pub fn encode(&self) -> [u8; RECORD_LEN] {
        let mut bytes = [0u8; RECORD_LEN];
        bytes[0] = self.kind as u8;
        bytes[1] = self.display;
        bytes[2..4].copy_from_slice(&self.code.to_be_bytes());
        bytes[4..8].copy_from_slice(&self.value.to_be_bytes());
        bytes[8..10].copy_from_slice(&self.x.to_be_bytes());
        bytes[10..12].copy_from_slice(&self.y.to_be_bytes());
        bytes[12..14].copy_from_slice(&self.buttons.to_be_bytes());
        bytes[14..16].copy_from_slice(&self.modifiers.to_be_bytes());
        bytes[16..20].copy_from_slice(&self.sequence.to_be_bytes());
        bytes
    }

    pub fn decode(bytes: &[u8; RECORD_LEN]) -> Result<InputRecord, InputError> {
        let u16_at = |offset: usize| u16::from_be_bytes([bytes[offset], bytes[offset + 1]]);
        let u32_at = |offset: usize| {
            u32::from_be_bytes([bytes[offset], bytes[offset + 1], bytes[offset + 2], bytes[offset + 3]])
        };
        Ok(InputRecord {
            kind: InputKind::try_from(bytes[0])?,
            display: bytes[1],
            code: u16_at(2),
            value: u32_at(4) as i32,
            x: u16_at(8),
            y: u16_at(10),
            buttons: u16_at(12),
            modifiers: u16_at(14),
            sequence: u32_at(16),
        })
    }

    /// Decodes a data channel message that holds one or more records.
    pub fn decode_all(message: &[u8]) -> Result<Vec<InputRecord>, InputError> {
        if message.is_empty() || message.len() % RECORD_LEN != 0 {
            return Err(InputError::BadLength(message.len()));
        }
        message
            .chunks_exact(RECORD_LEN)
            .map(|chunk| InputRecord::decode(chunk.try_into().expect("chunks_exact yields whole records")))
            .collect()
    }
}

/// Returns true when sequence `a` comes after `b`, with wrap-around.
pub fn sequence_after(a: u32, b: u32) -> bool {
    a != b && a.wrapping_sub(b) < u32::MAX / 2
}
