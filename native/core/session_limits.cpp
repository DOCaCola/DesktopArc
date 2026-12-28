// SPDX-License-Identifier: MPL-2.0
#include "worker.hpp"

namespace arc::host {
namespace {
using namespace std::chrono_literals;
constexpr auto warning_window = 60s;
std::string warning(pb::SessionEndReason reason, uint32_t seconds, bool withdrawn) {
    pb::ControlMessage message;
    auto value = message.mutable_session_end_warning();
    value->set_reason(reason);
    value->set_seconds_left(seconds);
    value->set_withdrawn(withdrawn);
    return message.SerializeAsString();
}
} // namespace

std::pair<Time, pb::SessionEndReason> Worker::Connection::limit() const {
    if (session.controls() && idle.count() && last_input + idle <= cutoff)
        return {last_input + idle, pb::SESSION_END_REASON_IDLE_TIMEOUT};
    return {cutoff, pb::SESSION_END_REASON_TIME_LIMIT};
}

Time Worker::Connection::deadline() const {
    if (session.stage() != Stage::Active)
        return Time::max();
    auto [end, reason] = limit();
    return end == Time::max() || warned == reason ? end : end - warning_window;
}

Time Worker::deadline() const {
    auto due = prompt ? prompt->deadline : Time::max();
    for (auto &entry : connections)
        due = std::min(due, entry.second.deadline());
    return std::min({due, events.display_deadline(), broker_retry});
}

void Worker::activity(ConnectionId id, Time now) {
    auto &connection = connections.at(id);
    connection.last_input = now;
    if (connection.warned == pb::SESSION_END_REASON_IDLE_TIMEOUT) {
        notice(id).mutable_control()->add_messages(warning(connection.warned, 0, true));
        connection.warned = pb::SESSION_END_REASON_UNSPECIFIED;
    }
}

void Worker::expire(Context context) {
    if (broker_retry != Time::max() && broker_retry <= context.now)
        dial_broker();
    events.expire_displays(context.now);
    if (prompt && prompt->deadline <= context.now)
        answer(prompt->id, Deny::Timeout, context);
    bool changed = false;
    for (auto it = connections.begin(); it != connections.end();) {
        auto &[id, connection] = *it++;
        if (context.now < connection.deadline())
            continue;
        auto [end, reason] = connection.limit();
        if (context.now >= end) {
            retire(id, reason == pb::SESSION_END_REASON_IDLE_TIMEOUT ? ipc::IDLE_TIMEOUT : ipc::TIME_LIMIT);
            changed = true;
        } else {
            auto left = std::chrono::ceil<std::chrono::seconds>(end - context.now);
            notice(id).mutable_control()->add_messages(warning(reason, uint32_t(left.count()), false));
            connection.warned = reason;
        }
    }
    if (changed)
        participants();
}
} // namespace arc::host
