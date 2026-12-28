// SPDX-License-Identifier: MPL-2.0
#include "worker_bridge.hpp"
#include "control_secrets.hpp"
#include <limits>

namespace arc::host {
WorkerBridge::WorkerBridge(const identity::Device &key, Access &access, ServiceEvents &owner)
    : identity(key), store(access), events(owner) {
}
WorkerBridge::~WorkerBridge() {
    stop();
}
void WorkerBridge::start(std::shared_ptr<arc::ipc::WorkerChannel> next) {
    stop();
    if (generation == std::numeric_limits<uint64_t>::max())
        throw std::overflow_error("worker generation exhausted");
    dispatcher = std::make_unique<Worker>(++generation, identity, store, events);
    channel = std::move(next);
}
void WorkerBridge::console_result(WorkerConnection peer, const pb::ConsoleSignInResult &outcome, Time deadline) {
    if (!running() || peer.generation != generation)
        return;
    dispatcher->console_result(peer.id, outcome);
    flush_notices(deadline);
}
void WorkerBridge::on_media(std::function<void(WorkerConnection, uint64_t)> notify) {
    dispatcher->on_media([notify = std::move(notify), current = generation](ConnectionId id, uint64_t request) {
        notify({current, id}, request);
    });
}
void WorkerBridge::media_ready(WorkerConnection connection, uint64_t request, Time deadline) {
    // A producer can finish posting after the previous generation was revoked.
    if (!running() || connection.generation != generation)
        return;
    dispatcher->media_ready(connection.id, request);
    flush_notices(deadline);
}
void WorkerBridge::user_event(std::shared_ptr<UserCommands> source, ipc::UserPacket packet,
                              Context context, Time deadline) {
    dispatcher->user_event(std::move(source), packet, context);
    flush_notices(deadline);
}
void WorkerBridge::stream_event(AgentCommands &source, const pb::AgentEvent &event, Time deadline) {
    dispatcher->stream_event(source, event, Clock::now());
    flush_notices(deadline);
}
void WorkerBridge::attach_console(std::shared_ptr<AgentCommands> agent, Time deadline, const pb::AgentReady *ready) {
    dispatcher->attach_console(std::move(agent), ready);
    flush_notices(deadline);
}
void WorkerBridge::audio_endpoints(AgentCommands &source, std::optional<AudioReport> report, Time deadline) {
    dispatcher->audio_endpoints(source, std::move(report));
    flush_notices(deadline);
}
Time WorkerBridge::feedback(Time now, Time deadline) {
    try {
        return dispatcher->feedback(now, [&](ConnectionId id, const pb::GamepadMessage &message) {
            ipc::Reply event;
            auto header = event.mutable_header();
            header->set_version(1);
            header->set_generation(generation);
            header->set_connection(id);
            event.set_gamepad_feedback(message.SerializeAsString());
            channel->send(frame(event), deadline);
        });
    } catch (...) {
        stop();
        throw;
    }
}
void WorkerBridge::stop() noexcept {
    dispatcher.reset();
    channel.reset();
}
void WorkerBridge::permit(ConnectionId id, Time deadline) {
    ipc::Reply event;
    auto header = event.mutable_header();
    header->set_version(1);
    header->set_generation(generation);
    header->set_connection(id);
    event.mutable_permit()->set_negotiation(dispatcher->permit_answer(id));
    channel->send(frame(event), deadline);
}
WorkerConnection WorkerBridge::open(identity::PublicKey peer, const pb::Hello &policy,
                                    std::optional<std::string> address, Time deadline) {
    try {
        auto id = dispatcher->open(std::move(peer), policy, std::move(address));
        permit(id, deadline);
        return {generation, id};
    } catch (...) {
        stop();
        throw;
    }
}
void WorkerBridge::set_broker(std::shared_ptr<BrokerState> state, std::string host_name, BrokerStart start,
                              Time deadline) {
    if (start == BrokerStart::Startup)
        dispatcher->start_broker(std::move(state), std::move(host_name));
    else
        dispatcher->set_broker(std::move(state), std::move(host_name));
    flush_notices(deadline);
}
WorkerConnection WorkerBridge::attach(std::shared_ptr<DirectEndpoint> endpoint, pb::Hello policy,
                                      std::string address, Time deadline) {
    auto id = dispatcher->attach(std::move(endpoint), std::move(policy), std::move(address));
    ipc::Reply event;
    event.mutable_direct_open();
    complete({generation, id}, std::move(event), deadline);
    return {generation, id};
}
void WorkerBridge::complete(WorkerConnection connection, ipc::Reply reply, Time deadline) {
    check_generation(connection);
    auto header = reply.mutable_header();
    header->set_version(1);
    header->set_generation(generation);
    header->set_connection(connection.id);
    try {
        channel->send(frame(reply), deadline);
    } catch (...) {
        stop();
        throw;
    }
}
void WorkerBridge::disconnected(WorkerConnection connection, Time deadline) {
    check_generation(connection);
    dispatcher->disconnect(connection.id, Clock::now());
    ipc::Reply event;
    event.mutable_closed();
    complete(connection, std::move(event), deadline);
    flush_notices(deadline);
}
void WorkerBridge::check_generation(WorkerConnection connection) const {
    if (!running() || connection.generation != generation)
        throw std::invalid_argument("stale worker connection");
}
void WorkerBridge::renegotiate(WorkerConnection connection, Time deadline) {
    check_generation(connection);
    try {
        permit(connection.id, deadline);
    } catch (...) {
        stop();
        throw;
    }
}
void WorkerBridge::select_displays(WorkerConnection connection, std::span<const uint8_t> permitted) {
    check_generation(connection);
    dispatcher->select_displays(connection.id, permitted);
}
void WorkerBridge::flush_notices(Time deadline) {
    for (auto &event : dispatcher->take_notices()) {
        auto id = event.header().connection();
        complete({generation, id}, std::move(event), deadline);
    }
}
bool WorkerBridge::answer(ApprovalId id, std::variant<Allow, Deny> decision, Context context, Time deadline) {
    try {
        dispatcher->expire(context);
        bool accepted = dispatcher->answer(id, std::move(decision), context);
        flush_notices(deadline);
        return accepted;
    } catch (...) {
        stop();
        throw;
    }
}
void WorkerBridge::expire(Context context, Time deadline) {
    try {
        dispatcher->expire(context);
        flush_notices(deadline);
    } catch (...) {
        stop();
        throw;
    }
}
void WorkerBridge::handle(std::string_view command, Context context, Time deadline) {
    try {
        auto reply = dispatcher->receive(command, context);
        flush_notices(deadline);
        if (reply)
            channel->send(*reply, deadline);
    } catch (...) {
        stop();
        throw;
    }
}
void WorkerBridge::dispatch(Time deadline, const std::function<Context()> &context) {
    try {
        auto message = channel->receive(deadline);
        Wipe clear(message);
        handle(message, context(), deadline);
    } catch (...) {
        stop();
        throw;
    }
}
} // namespace arc::host
