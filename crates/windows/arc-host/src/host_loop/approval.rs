// SPDX-License-Identifier: MPL-2.0

//! Attended approval, design document 06.
//!
//! A client without an account asks the person signed in at the console to
//! allow its session. The arc-user helper shows the request in a dialog on
//! that person's desktop, so the request needs a running helper and an
//! unlocked console. The host declines a request that stays unanswered for
//! 60 seconds, and closes the dialog when the client leaves first. The
//! helper shows one dialog at a time, so while one waits the host declines
//! the request of another client that joins the session.

use std::time::{Duration, Instant};

use arc_proto::v1::user_command::Body as UserCommand;
use arc_proto::v1::{ApprovalChoice, ApprovalPrompt, ApprovalReply};
use arc_session::{ApprovalAnswer, ApprovalRequest, SignInServices};
use serde_json::json;
use windows::Win32::System::RemoteDesktop::{
    WTS_SESSIONSTATE_LOCK, WTSFreeMemory, WTSINFOEXW, WTSQuerySessionInformationW, WTSSessionInfoEx,
};
use windows::core::PWSTR;

use super::{ClientId, HostLoop};
use crate::audit;

/// How long the person at the console has to answer.
const ANSWER_TIME: Duration = Duration::from_secs(60);

/// The request the helper's dialog shows.
pub(super) struct PendingApproval {
    pub(super) request: u64,
    deadline: Instant,
    /// The user signed in at the console, who becomes the session's account.
    account: String,
}

impl HostLoop {
    /// Shows the request to the person at the console, or answers it at once
    /// when no one is signed in there, the console is locked, or another
    /// request waits.
    pub(super) fn ask_approval(&mut self, id: ClientId, request: ApprovalRequest) {
        let Some(session) = self.session.as_mut() else {
            return;
        };
        let another_waits = session.clients.iter().any(|client| client.approval.is_some());
        let Some(client) = session.client_mut(id) else {
            return;
        };
        // A brokered client's requester is the account the broker signed in.
        let requester_name = client.origin.account_name().unwrap_or(&request.requester_name).to_string();
        client.participant_name = requester_name.clone();
        tracing::info!(client = id, requester = requester_name, control = request.control, "attended request");
        self.audit.record(
            "approval_request",
            json!({
                "device": client.fingerprint_hex(),
                "device_name": request.device_name,
                "origin": client.origin.to_string(),
                "requester": requester_name,
                "control": request.control,
            }),
        );
        if another_waits {
            let reason = "the person at the host is answering another request, try again shortly";
            self.answer_approval(id, ApprovalAnswer::Declined(reason.into()), "another request waits");
            return;
        }
        let account = match self.user_session.map(unlocked_console_user).transpose() {
            Ok(account) => account.flatten(),
            Err(error) => {
                tracing::warn!(%error, "the console session's state is unknown");
                None
            }
        };
        let Some(account) = account else {
            self.answer_approval(id, ApprovalAnswer::NoOnePresent, "no one present");
            return;
        };
        self.approval_requests += 1;
        let request_number = self.approval_requests;
        self.user.send(UserCommand::AskApproval(ApprovalPrompt {
            request: request_number,
            requester_name,
            device_name: request.device_name,
            fingerprint: request.fingerprint.display_groups(),
            control: request.control,
            seconds: ANSWER_TIME.as_secs() as u32,
        }));
        if let Some(client) = self.session.as_mut().and_then(|session| session.client_mut(id)) {
            client.approval =
                Some(PendingApproval { request: request_number, deadline: Instant::now() + ANSWER_TIME, account });
        }
    }

    /// The person at the console chose in the dialog.
    pub(super) fn approval_reply(&mut self, reply: ApprovalReply) {
        let Some((id, pending)) = self.session.as_mut().and_then(|session| {
            session.clients.iter_mut().find_map(|client| {
                client.approval.take_if(|pending| pending.request == reply.request).map(|pending| (client.id, pending))
            })
        }) else {
            return;
        };
        let (answer, outcome) = match reply.choice() {
            ApprovalChoice::Allow => (ApprovalAnswer::Allowed { control: true, account: pending.account }, "allowed"),
            ApprovalChoice::AllowViewOnly => {
                (ApprovalAnswer::Allowed { control: false, account: pending.account }, "allowed view only")
            }
            ApprovalChoice::Decline | ApprovalChoice::Unspecified => {
                (ApprovalAnswer::Declined("the person at the host declined the request".into()), "declined")
            }
        };
        self.answer_approval(id, answer, outcome);
    }

    /// Declines requests that stayed unanswered for too long.
    pub(super) fn check_approvals(&mut self, now: Instant) {
        let expired: Vec<(ClientId, PendingApproval)> = self
            .session
            .iter_mut()
            .flat_map(|session| session.clients.iter_mut())
            .filter_map(|client| {
                client.approval.take_if(|pending| pending.deadline <= now).map(|pending| (client.id, pending))
            })
            .collect();
        for (id, pending) in expired {
            self.user.send(UserCommand::CloseApproval(pending.request));
            let reason = "the person at the host did not answer in time";
            self.answer_approval(id, ApprovalAnswer::Declined(reason.into()), "not answered");
        }
    }

    /// The helper stopped while its dialog was open, as when the user signed out.
    pub(super) fn approval_helper_stopped(&mut self) {
        let waiting: Vec<ClientId> = self
            .session
            .iter_mut()
            .flat_map(|session| session.clients.iter_mut())
            .filter_map(|client| client.approval.take().map(|_| client.id))
            .collect();
        for id in waiting {
            self.answer_approval(id, ApprovalAnswer::NoOnePresent, "the user signed out");
        }
    }

    fn answer_approval(&mut self, id: ClientId, answer: ApprovalAnswer, outcome: &str) {
        let computer_in_use = self.computer_in_use();
        let before = self.standing(id);
        let Some(client) = self.session.as_mut().and_then(|session| session.client_for_sign_in(id)) else {
            return;
        };
        tracing::info!(client = id, outcome, "attended request answered");
        self.audit.record(
            "approval_answer",
            json!({ "device": client.fingerprint_hex(), "origin": client.origin.to_string(), "answer": outcome }),
        );
        let mut services = SignInServices {
            authenticator: &self.authenticator,
            paired: &mut self.paired,
            limiter: &mut self.limiter,
            resume: &mut self.resume,
            now: Instant::now(),
            unix_time: audit::unix_time(),
            computer_in_use,
        };
        let actions = client.host.approval_answered(answer, &mut services);
        self.session_actions(id, before, actions);
    }
}

/// The user signed in at the console session, or none while it is locked.
fn unlocked_console_user(session_id: u32) -> windows::core::Result<Option<String>> {
    let mut buffer = PWSTR::null();
    let mut bytes = 0u32;
    unsafe { WTSQuerySessionInformationW(None, session_id, WTSSessionInfoEx, &mut buffer, &mut bytes)? };
    let info = unsafe { &*(buffer.0 as *const WTSINFOEXW) };
    let level = unsafe { info.Data.WTSInfoExLevel1 };
    unsafe { WTSFreeMemory(buffer.0.cast()) };
    let user: Vec<u16> = level.UserName.iter().copied().take_while(|&unit| unit != 0).collect();
    let locked = level.SessionFlags == WTS_SESSIONSTATE_LOCK as i32;
    Ok((!locked && !user.is_empty()).then(|| String::from_utf16_lossy(&user)))
}
