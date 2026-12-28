// SPDX-License-Identifier: MPL-2.0
#include "worker.hpp"

namespace arc::host {
bool Worker::user_command(const pb::UserCommand &command, bool watch) {
    if (!helper)
        return false;
    ipc::UserPacket packet;
    packet.set_grant(grant);
    packet.set_watch_copies(watch);
    packet.set_sync_sensitive(watch && events.clipboard.sync_sensitive());
    packet.set_command(command.SerializeAsString());
    return helper->enqueue(std::move(packet));
}
bool Worker::ask(const Approval &request, Time now) {
    if (now >= request.deadline)
        return false;
    pb::UserCommand command;
    auto &dialog = *command.mutable_ask_approval();
    dialog.set_request(request.id.serial);
    dialog.set_control(request.control);
    dialog.set_seconds(uint32_t(std::chrono::ceil<std::chrono::seconds>(request.deadline - now).count()));
    dialog.set_requester_name(request.requester);
    dialog.set_device_name(request.device);
    dialog.set_fingerprint(request.key.groups());
    return user_command(command);
}
void Worker::close_prompt() {
    if (prompt && helper && events.attended_helper) {
        pb::UserCommand command;
        command.set_close_approval(prompt->id.serial);
        user_command(command);
    }
    prompt.reset();
}
void Worker::refresh_files() {
    ConnectionId owner = 0;
    if (helper && console)
        for (auto &[id, connection] : connections)
            if (connection.session.controls()) {
                owner = id;
                break;
            }
    if (owner == file_owner)
        return;
    if (file_owner) {
        if (connections.contains(file_owner))
            notice(file_owner).mutable_files();
        pb::UserCommand release;
        release.set_session_ended(true);
        user_command(release);
    }
    file_owner = 0;
    awaiting_file = false;
    ++grant;
    if (owner) {
        pb::UserCommand command;
        auto &policy = *command.mutable_file_policy();
        policy = events.files;
        policy.set_client_name(connections.at(owner).session.device_name());
        if (user_command(command, policy.may_send() && events.clipboard.to_client()))
            file_owner = owner;
    }
}

void Worker::user_event(std::shared_ptr<UserCommands> source, const ipc::UserPacket &packet, Context context) {
    pb::UserEvent event;
    if (packet.has_event() && !event.ParseFromString(packet.event()))
        return;
    // The launcher verifies ready against its process and session before posting.
    if (event.has_ready() || packet.body_case() == ipc::UserPacket::BODY_NOT_SET) {
        if (!event.has_ready() && source != helper)
            return;
        helper.reset();
        refresh_files();
        if (events.attended_helper && prompt)
            answer(prompt->id, Deny::Absent, context);
        if (event.has_ready()) {
            helper = std::move(source);
            refresh_files();
        }
        return;
    }
    if (!helper || helper != source)
        return;
    if (event.has_approval_reply()) {
        auto &result = event.approval_reply();
        if (!events.attended_helper || !prompt || prompt->id.serial != result.request())
            return;
        if (result.choice() == pb::APPROVAL_CHOICE_ALLOW || result.choice() == pb::APPROVAL_CHOICE_ALLOW_VIEW_ONLY)
            answer(prompt->id, Allow{"Attended", result.choice() == pb::APPROVAL_CHOICE_ALLOW}, context);
        else
            answer(prompt->id, Deny::Declined, context);
        return;
    }
    if (!file_owner || packet.grant() != grant)
        return;
    if (event.has_files() && !awaiting_file && !event.files().empty() && event.files().size() <= max_channel_message) {
        auto out = notice(file_owner).mutable_files();
        out->set_grant(grant);
        out->set_payload(std::move(*event.mutable_files()));
        awaiting_file = true;
    } else if (event.has_report()) {
        events.file_report(file_owner, event.report());
    } else if (event.has_shared_files() && events.files.may_send() && events.clipboard.to_client() &&
               clipboard_owner == file_owner && event.shared_files().list().size() <= max_channel_message &&
               event.shared_files().names().size() <= max_channel_message) {
        pb::AgentCommand command;
        *command.mutable_clipboard_file_list() = std::move(*event.mutable_shared_files());
        console->enqueue(std::move(command));
    }
}
} // namespace arc::host
