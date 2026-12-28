// SPDX-License-Identifier: MPL-2.0
#include "worker.hpp"
#include <limits>

namespace arc::host {
ipc::Reply &Worker::notice(ConnectionId id) {
    auto &message = notices.emplace_back();
    auto header = message.mutable_header();
    header->set_version(1);
    header->set_generation(generation);
    header->set_connection(id);
    return message;
}

// A pending connection cannot evict an authenticated one by announcing its key.
// Check the available seats again when the person at the host answers a prompt.
bool Worker::may_join(ConnectionId id, Context &context) const {
    auto &key = connections.at(id).session.fingerprint();
    unsigned others = 0;
    bool replacing = false;
    for (auto &[peer, connection] : connections) {
        auto &session = connection.session;
        if (peer == id || session.stage() != Stage::Active)
            continue;
        if (session.fingerprint() == key)
            replacing = true;
        else
            ++others;
    }
    // Even when nobody currently holds input, a later join starts view-only.
    context.input_available &= others == 0;
    return replacing || !others || (context.session_joining && others < max_participants);
}

void Worker::participants(ConnectionId recipient, ipc::Controls *response) {
    pb::ControlMessage message;
    auto list = message.mutable_participants();
    for (auto &[id, connection] : connections)
        if (connection.session.stage() == Stage::Active)
            *list->add_participants() = connection.session.participant(uint32_t(id));
    for (auto &item : list->participants()) {
        list->set_your_id(item.id());
        auto out = item.id() == recipient ? response : notice(item.id()).mutable_control();
        out->add_messages(message.SerializeAsString());
    }
}

void Worker::changed(ConnectionId id, Stage before, bool controlled, Actions actions, Context context,
                     ipc::Controls &response) {
    auto &connection = connections.at(id);
    auto &session = connection.session;
    if (before != Stage::Approval && session.stage() == Stage::Approval) {
        if (prompt) {
            actions = session.answer(Deny::Busy, context);
        } else {
            if (last_prompt == std::numeric_limits<uint64_t>::max())
                throw std::overflow_error("approval sequence exhausted");
            auto &request = std::get<Approval>(actions.front());
            request.id = {generation, ++last_prompt};
            auto account = helper ? helper->unlocked_user() : std::nullopt;
            if (!events.attended_helper || (account && ask(request, context.now)))
                prompt = Prompt{id, request.id, request.deadline, account.value_or("")};
            else
                actions = session.answer(Deny::Absent, context);
        }
    }
    bool joined = session.stage() == Stage::Active && before != Stage::Active;
    if (joined) {
        auto &login = std::get<SignedIn>(actions.back());
        connection.idle = std::chrono::seconds(context.idle_seconds);
        if (context.session_seconds)
            connection.cutoff = login.start + std::chrono::seconds(context.session_seconds);
        connection.last_input = context.now;
        for (auto &[other, previous] : connections) {
            if (other != id && previous.session.stage() == Stage::Active &&
                previous.session.fingerprint() == session.fingerprint()) {
                retire(other, ipc::REPLACED);
                break;
            }
        }
    }
    if (session.controls() && !controlled) {
        // Release held keys and virtual devices before the new client can
        // submit input. The transport is never trusted to arbitrate ownership.
        for (auto &[other, previous] : connections) {
            if (other != id && previous.session.controls()) {
                activity(other, context.now);
                controls(other, previous.session.input(false), *notice(other).mutable_control());
            }
        }
    }
    if (!joined && session.stage() == Stage::Active && controlled != session.controls())
        activity(id, context.now);
    if (session.stage() == Stage::Ended) {
        connection.release_input();
        if (before == Stage::Active)
            refresh_sound();
        if (controlled)
            events.action(id, InputReleased{});
    }
    bool removed = !actions.empty() && std::holds_alternative<AccessRemoved>(actions.front());
    controls(id, std::move(actions), response);
    refresh_clipboard();
    if (joined && endpoint_message)
        response.add_messages(*endpoint_message);
    if (removed) {
        retire(id, ipc::ACCESS_REMOVED);
        participants();
        return;
    }
    if ((before == Stage::Active) != (session.stage() == Stage::Active) || controlled != session.controls())
        participants(id, &response);
}

bool Worker::answer(ApprovalId token, std::variant<Allow, Deny> decision, Context context) {
    if (!prompt || prompt->id != token)
        return false;
    auto id = prompt->connection;
    close_prompt();
    auto &session = connections.at(id).session;
    if (std::holds_alternative<Allow>(decision) && !may_join(id, context))
        decision = Deny::Busy;
    ipc::Controls response;
    changed(id, Stage::Approval, false, session.answer(std::move(decision), context), context, response);
    *notice(id).mutable_control() = std::move(response);
    return true;
}
bool Worker::presence(ConnectionId id, const std::string &bytes) {
    auto &session = connections.at(id).session;
    if (session.stage() != Stage::Active || session.controls())
        return false;
    pb::PresencePointer cursor;
    if (bytes.size() > 64 * 1024 || !cursor.ParseFromString(bytes) || cursor.display() >= max_displays ||
        cursor.x() > UINT16_MAX || cursor.y() > UINT16_MAX)
        return false;
    // Reconstruct from the approved fields. Never forward a supplied ID
    // or unknown extensions to another client.
    pb::ParticipantPointer pointer;
    pointer.set_participant(uint32_t(id));
    pointer.set_display(cursor.display());
    pointer.set_x(cursor.x());
    pointer.set_y(cursor.y());
    pointer.set_visible(cursor.visible());
    auto data = pointer.SerializeAsString();
    for (auto &[other, connection] : connections)
        if (other != id && connection.session.stage() == Stage::Active)
            notice(other).set_participant_pointer(data);
    return true;
}
} // namespace arc::host
