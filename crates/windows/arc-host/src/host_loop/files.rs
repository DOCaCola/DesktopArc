// SPDX-License-Identifier: MPL-2.0

//! File transfer, design document 16.
//!
//! The arc-user helper reads and writes the files with the signed-in user's
//! token, and the host loop passes the files channel through. While no
//! helper runs, because nobody is signed in at the console, the session's
//! own `FileTransfers` refuses every offer, so the client always gets an
//! answer.

use arc_files::{ReceivePolicy, TransferEvent};
use arc_proto::Message;
use arc_proto::v1::agent_command::Body as AgentCommand;
use arc_proto::v1::user_command::Body as UserCommand;
use arc_proto::v1::user_event::Body as UserEvent;
use arc_proto::v1::{
    ClipboardFiles, FileCancel, FileMessage, FileRefusal, FileTransferReport, FileTransferStage, UserFilePolicy,
    file_message,
};
use serde_json::json;

use super::HostLoop;
use crate::user_helper::UserNotice;

impl HostLoop {
    /// A message from the client's files channel.
    pub(super) fn files_from_client(&mut self, data: Vec<u8>) {
        if self.user_session.is_some() {
            self.user.send(UserCommand::Files(data));
            return;
        }
        let policy = self.file_policy();
        let Some(session) = self.session.as_mut() else {
            return;
        };
        let (reason, message) = if policy.allowed {
            (FileRefusal::NoDestination, "nobody is signed in on the host".to_string())
        } else {
            (policy.refusal(), policy.message)
        };
        session.file_refusals.set_policy(ReceivePolicy::Refused { reason, message });
        match session.file_refusals.peer_message(&data) {
            Ok(events) => {
                for event in events {
                    if let TransferEvent::Send(message) = event {
                        session.send_files(message.encode_to_vec());
                    }
                }
            }
            Err(error) => tracing::debug!(%error, "a files channel message does not decode"),
        }
    }

    /// Tells the helper which directions the session may transfer files in.
    pub(super) fn send_file_policy(&self) {
        self.user.send(UserCommand::FilePolicy(self.file_policy()));
    }

    /// The host user copied files. The helper lists them for the agent's
    /// clipboard offer when the client may receive files and the host's
    /// clipboard.
    fn copied_files(&mut self, files: ClipboardFiles) {
        let shared = self.config.clipboard_to_client && self.file_policy().may_send;
        tracing::info!(copy = files.copy, files = files.paths.len(), shared, "copied files on the host");
        if shared {
            self.user.send(UserCommand::ShareFiles(files));
        }
    }

    /// The client copied files. The helper offers them to the host's apps
    /// when files may come from the client and its clipboard.
    pub(super) fn client_files(&mut self, list: Vec<u8>) {
        let placed = self.user_session.is_some() && self.config.clipboard_from_client && self.file_policy().allowed;
        tracing::info!(placed, "the client copied files");
        if placed {
            self.user.send(UserCommand::PlaceClientFiles(list));
        }
    }

    /// Files travel only for a signed-in client that owns input, in the
    /// directions the host settings allow. The size limit applies to files
    /// the client sends.
    fn file_policy(&self) -> UserFilePolicy {
        let controlling = self.session.as_ref().filter(|session| session.signed_in() && session.host.may_control());
        let (refusal, message) = if !self.config.receives_files() {
            (FileRefusal::Off, "file transfer to this host is turned off")
        } else if controlling.is_none() {
            (FileRefusal::NotPermitted, "only a client that owns input transfers files")
        } else {
            (FileRefusal::Unspecified, "")
        };
        UserFilePolicy {
            allowed: refusal == FileRefusal::Unspecified,
            max_bytes: self.config.file_transfer_max_bytes,
            refusal: refusal as i32,
            message: message.into(),
            may_send: controlling.is_some() && self.config.sends_files(),
            client_name: controlling.map(|session| session.client_name.clone()).unwrap_or_default(),
        }
    }

    pub(super) fn user_notice(&mut self, notice: UserNotice) {
        match notice {
            UserNotice::Started(ready) => {
                tracing::info!(session = ready.session_id, pid = ready.process_id, "user helper ready");
                self.user_session = Some(ready.session_id);
                self.send_file_policy();
            }
            UserNotice::Stopped => {
                self.user_session = None;
                self.cancel_helper_transfers();
                self.approval_helper_stopped();
            }
            UserNotice::Event(UserEvent::Files(data)) => {
                if let Some(session) = &self.session {
                    session.send_files(data);
                }
            }
            UserNotice::Event(UserEvent::Report(report)) => self.transfer_report(report),
            UserNotice::Event(UserEvent::SharedFiles(list)) => self.agent.send(AgentCommand::ClipboardFileList(list)),
            UserNotice::Event(UserEvent::CopiedFiles(files)) => self.copied_files(files),
            UserNotice::Event(UserEvent::ApprovalReply(reply)) => self.approval_reply(reply),
            UserNotice::Event(UserEvent::Ready(_)) => {}
        }
    }

    /// The helper's running transfers ended with it, so the client hears
    /// that they were cancelled.
    fn cancel_helper_transfers(&mut self) {
        let Some(session) = self.session.as_mut() else {
            return;
        };
        for (sending, transfer) in std::mem::take(&mut session.running_transfers) {
            let cancel = FileCancel {
                transfer,
                by_receiver: !sending,
                message: "the host's file helper stopped, for example because the user signed out".into(),
            };
            let message = FileMessage { body: Some(file_message::Body::Cancel(cancel)) };
            session.send_files(message.encode_to_vec());
        }
    }

    /// Keeps track of the running transfers and records each start and end
    /// in the audit log, without file names. The start carries the item count
    /// and size, and the transfer number ties the end to it.
    fn transfer_report(&mut self, report: FileTransferReport) {
        let stage = report.stage();
        let Some(session) = self.session.as_mut() else {
            return;
        };
        let key = (report.sending, report.transfer);
        if stage == FileTransferStage::Started {
            session.running_transfers.push(key);
        } else {
            session.running_transfers.retain(|running| *running != key);
        }
        let direction = if report.sending { "host_to_client" } else { "client_to_host" };
        let mut details = json!({
            "device": session.fingerprint_hex(),
            "device_name": session.client_name,
            "direction": direction,
            "transfer": report.transfer,
            "stage": stage.as_str_name(),
            "message": report.message,
        });
        if stage == FileTransferStage::Started {
            details["items"] = json!(report.items);
            details["bytes"] = json!(report.total_bytes);
        }
        tracing::info!(direction, stage = stage.as_str_name(), "file transfer");
        self.audit.record("file_transfer", details);
    }
}
