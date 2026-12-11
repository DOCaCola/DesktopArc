// SPDX-License-Identifier: MPL-2.0

//! Game controllers, design document 11.
//!
//! The client that owns input passes its controllers, and the host plugs in
//! a virtual controller for each through an installed ViGEmBus driver. The
//! motors a game sets go back to that client as feedback. The virtual
//! controllers go when input leaves the client or the session ends.

use arc_proto::Message;
use arc_proto::channel::Channel;
use arc_proto::v1::control_message::Body;
use arc_proto::v1::{
    ErrorCode, GamepadArrived, GamepadFeedback, GamepadKind, GamepadMessage, GamepadStatus, gamepad_message,
};

use super::{ClientId, HostLoop};
use crate::gamepads::{Gamepads, Motors};

impl HostLoop {
    /// Connects to the driver when a client starts and no connection
    /// exists yet, so a driver installed later serves the next client.
    /// Hosts without the driver offer no game controllers.
    pub(super) fn gamepads_available(&mut self) -> bool {
        if self.gamepads.is_none() {
            match Gamepads::connect(self.motors_sender.clone()) {
                Ok(gamepads) => self.gamepads = Some(gamepads),
                Err(error) => tracing::info!(%error, "no virtual game controllers without ViGEmBus"),
            }
        }
        self.gamepads.is_some()
    }

    /// Plugs in a virtual controller for the client's controller and tells
    /// the client whether games see it.
    pub(super) fn gamepad_arrived(&mut self, id: ClientId, arrived: GamepadArrived) {
        let Some(gamepads) = self.gamepads.as_mut() else {
            return;
        };
        let status = match gamepads.attach(arrived.index) {
            Ok(()) => {
                tracing::info!(client = id, index = arrived.index, name = arrived.name, "virtual controller attached");
                GamepadStatus {
                    index: arrived.index,
                    attached: true,
                    emulated: GamepadKind::Xbox as i32,
                    message: String::new(),
                }
            }
            Err(error) => {
                tracing::warn!(%error, client = id, index = arrived.index, "virtual controller not attached");
                GamepadStatus {
                    index: arrived.index,
                    attached: false,
                    emulated: GamepadKind::Xbox as i32,
                    message: format!("the virtual controller could not be attached: {error}"),
                }
            }
        };
        self.send_to(id, Body::GamepadStatus(status));
    }

    pub(super) fn gamepad_removed(&mut self, index: u32) {
        if let Some(gamepads) = self.gamepads.as_mut() {
            gamepads.remove(index);
        }
    }

    pub(super) fn remove_gamepads(&mut self) {
        if let Some(gamepads) = self.gamepads.as_mut() {
            gamepads.remove_all();
        }
    }

    /// A controller state from the client's gamepad channel, applied while the client owns input.
    pub(super) fn gamepad_from_client(&mut self, id: ClientId, data: Vec<u8>) {
        let Some(client) = self.session.as_mut().and_then(|session| session.client_mut(id)) else {
            return;
        };
        if !client.host.may_control() {
            return;
        }
        let message = match GamepadMessage::decode(data.as_slice()) {
            Ok(message) => message,
            Err(error) => {
                self.send_error(id, ErrorCode::InvalidMessage, format!("controller message does not decode: {error}"));
                return;
            }
        };
        let Some(gamepad_message::Body::State(state)) = message.body else {
            tracing::debug!(client = id, "the client sent controller feedback");
            return;
        };
        if let Some(gamepads) = self.gamepads.as_mut()
            && gamepads.apply(&state)
        {
            client.input_arrived();
        }
    }

    /// A game set the motors of a virtual controller.
    pub(super) fn gamepad_motors(&mut self, motors: Motors) {
        if let Some(feedback) = self.gamepads.as_mut().and_then(|gamepads| gamepads.motors_changed(&motors)) {
            self.send_gamepad_feedback(feedback);
        }
    }

    /// Sends the feedback of running motors again, so the client keeps them running.
    pub(super) fn repeat_gamepad_feedback(&mut self) {
        let Some(gamepads) = self.gamepads.as_mut() else {
            return;
        };
        for feedback in gamepads.repeat() {
            self.send_gamepad_feedback(feedback);
        }
    }

    /// Feedback goes to the client that owns input, whose controllers the virtual ones are.
    fn send_gamepad_feedback(&self, feedback: GamepadFeedback) {
        let Some(client) = self.session.as_ref().and_then(|session| session.controller()) else {
            return;
        };
        let message = GamepadMessage { body: Some(gamepad_message::Body::Feedback(feedback)) };
        if let Err(error) = client.transport.send(Channel::Gamepad, message.encode_to_vec()) {
            tracing::debug!(%error, client = client.id, "controller feedback not sent");
        }
    }
}
