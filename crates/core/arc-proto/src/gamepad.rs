// SPDX-License-Identifier: MPL-2.0

//! Bits of `GamepadState.buttons`, design document 11. The order follows
//! SDL3's gamepad buttons, so clients that read controllers through SDL3
//! pass its button numbers on as bit positions.

/// The bottom face button, A on Xbox controllers and Cross on PlayStation ones.
pub const SOUTH: u32 = 1 << 0;
pub const EAST: u32 = 1 << 1;
pub const WEST: u32 = 1 << 2;
pub const NORTH: u32 = 1 << 3;
/// View, Share, or Minus.
pub const BACK: u32 = 1 << 4;
/// The Xbox, PS, or Home button.
pub const GUIDE: u32 = 1 << 5;
/// Menu, Options, or Plus.
pub const START: u32 = 1 << 6;
pub const LEFT_STICK: u32 = 1 << 7;
pub const RIGHT_STICK: u32 = 1 << 8;
pub const LEFT_SHOULDER: u32 = 1 << 9;
pub const RIGHT_SHOULDER: u32 = 1 << 10;
pub const DPAD_UP: u32 = 1 << 11;
pub const DPAD_DOWN: u32 = 1 << 12;
pub const DPAD_LEFT: u32 = 1 << 13;
pub const DPAD_RIGHT: u32 = 1 << 14;
/// The Share button of Xbox Series controllers, the microphone button of
/// DualSense controllers, or the Capture button.
pub const MISC1: u32 = 1 << 15;
/// The upper paddle on the right back, P1 on Xbox Elite controllers.
pub const RIGHT_PADDLE1: u32 = 1 << 16;
pub const LEFT_PADDLE1: u32 = 1 << 17;
pub const RIGHT_PADDLE2: u32 = 1 << 18;
pub const LEFT_PADDLE2: u32 = 1 << 19;
/// A press on the touchpad.
pub const TOUCHPAD: u32 = 1 << 20;
