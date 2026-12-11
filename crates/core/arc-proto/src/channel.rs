// SPDX-License-Identifier: MPL-2.0

//! Data channel labels and delivery settings from design document 05.

/// How a data channel delivers messages.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Delivery {
    /// Reliable and ordered.
    Reliable,
    /// Unordered without retransmissions.
    Unreliable,
}

/// A data channel of the session.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum Channel {
    Control,
    Input,
    Pointer,
    Cursor,
    CursorPos,
    Clipboard,
    Files,
    Pen,
    Gamepad,
    Presence,
}

impl Channel {
    /// Every channel, in the order the transport writes queued messages
    /// when the send buffer frees up, so file chunks go last.
    pub const ALL: [Channel; 10] = [
        Channel::Control,
        Channel::Input,
        Channel::Pointer,
        Channel::Gamepad,
        Channel::Cursor,
        Channel::CursorPos,
        Channel::Presence,
        Channel::Clipboard,
        Channel::Pen,
        Channel::Files,
    ];

    pub fn label(self) -> &'static str {
        match self {
            Channel::Control => "control",
            Channel::Input => "input",
            Channel::Pointer => "pointer",
            Channel::Cursor => "cursor",
            Channel::CursorPos => "cursor-pos",
            Channel::Clipboard => "clipboard",
            Channel::Files => "files",
            Channel::Pen => "pen",
            Channel::Gamepad => "gamepad",
            Channel::Presence => "presence",
        }
    }

    pub fn from_label(label: &str) -> Option<Channel> {
        Channel::ALL.into_iter().find(|channel| channel.label() == label)
    }

    pub fn delivery(self) -> Delivery {
        match self {
            Channel::Pointer | Channel::CursorPos | Channel::Gamepad | Channel::Presence => Delivery::Unreliable,
            Channel::Control
            | Channel::Input
            | Channel::Cursor
            | Channel::Clipboard
            | Channel::Files
            | Channel::Pen => Delivery::Reliable,
        }
    }
}
