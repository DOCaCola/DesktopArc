// SPDX-License-Identifier: MPL-2.0
#include "broker_sessions.hpp"

namespace arc::direct {
using namespace std::chrono_literals;
using wire::Json;
namespace {
constexpr size_t queue_limit = 64, byte_limit = max_frame;
struct Closed {};
void handshake(BrokerPipe &pipe, desktoparc::worker::v1::BrokerAdmit admission,
               std::stop_token stop, BrokerSessions::Run run) {
    auto next = [&](std::string_view type) {
        auto text = pipe.poll(Clock::now() + 20s, stop);
        if (!text)
            throw std::runtime_error("broker handshake timed out");
        auto signal = wire::parse(wire::Link::Direct, *text);
        if (signal.at("type") == "bye")
            throw Closed{};
        if (signal.at("type") != type)
            throw std::invalid_argument("unexpected handshake message");
        return signal;
    };
    auto hello = next("hello");
    auto offer = next("offer");
    unsigned major = hello.at("protocol_major");
    if (auto report = check_version(major, 0)) {
        pipe.send(Json{{"type", "bye"}, {"reason", report->update_side() + "_outdated"},
                       {"message", refusal(*report)}}.dump());
        return;
    }
    auto sdp = offer.at("sdp").get<std::string>();
    admission.set_hello_key(hello.at("device_key").get<std::string>());
    admission.set_protocol_major(major);
    admission.set_fingerprint(std::string(identity::dtls_fingerprint(sdp)));
    admission.set_signature(offer.at("signature").get<std::string>());
    if (admission.hello_key().size() > 128 || admission.signature().size() > 128 ||
        admission.fingerprint().size() > 128)
        throw std::invalid_argument("oversized broker offer");
    run(pipe, std::move(admission), std::move(sdp));
}
} // namespace

void BrokerPipe::push(std::string text) {
    std::lock_guard lock(mutex);
    if (aborted || done)
        return;
    if (input.size() == queue_limit || input_bytes + text.size() > byte_limit)
        aborted = true;
    else {
        input_bytes += text.size();
        input.push_back(std::move(text));
    }
    changed.notify_one();
    if (wake_session)
        wake_session();
}
void BrokerPipe::abort() {
    std::lock_guard lock(mutex);
    aborted = true;
    changed.notify_one();
    if (wake_session)
        wake_session();
}
void BrokerPipe::send(std::string_view text) {
    auto packet = wire::broker_signal(id, Json::parse(text));
    std::lock_guard lock(mutex);
    if (aborted)
        throw Closed{};
    if (output.size() == queue_limit || output_bytes + packet.size() > byte_limit)
        throw std::length_error("broker session output queue full");
    output_bytes += packet.size();
    output.push_back(std::move(packet));
    if (output.size() == 1)
        wake_link();
}
std::optional<std::string> BrokerPipe::poll(Clock::time_point until, std::stop_token stop,
                                            const std::function<void()> &progress) {
    std::unique_lock lock(mutex);
    auto ready = [&] { return aborted || !input.empty(); };
    while (!ready() && !stop.stop_requested()) {
        auto now = Clock::now();
        if (now >= until)
            return {};
        auto due = progress ? std::min(until, now + 2ms) : until;
        if (!changed.wait_until(lock, stop, due, ready) && progress) {
            lock.unlock();
            progress();
            lock.lock();
        }
    }
    if (aborted || stop.stop_requested())
        throw Closed{};
    auto packet = std::move(input.front());
    input.pop_front();
    input_bytes -= packet.size();
    // Wakeups coalesce. A batch that arrived before RTC setup must still
    // be drained even when the first candidate cannot establish a path.
    if (!input.empty() && wake_session)
        wake_session();
    return packet;
}
void BrokerPipe::subscribe(std::function<void()> notify) {
    std::lock_guard lock(mutex);
    wake_session = std::move(notify);
}
void BrokerPipe::depart(std::string_view bye) {
    try {
        send(bye);
    } catch (const Closed &) {
    } catch (const std::length_error &) {
        // The channel is already full. Revocation still takes effect now.
    }
    abort();
}
void BrokerPipe::delivered() {
    std::lock_guard lock(mutex);
    output_bytes -= output.front().size();
    output.pop_front();
}
void BrokerPipe::finish() {
    std::lock_guard lock(mutex);
    done = true;
    wake_session = {};
    wake_link();
}
void BrokerSessions::reap() {
    std::erase_if(sessions, [this](auto &entry) {
        auto &pipe = *entry.second;
        std::lock_guard lock(pipe.mutex);
        // The service withdraws the link before it retires its sessions.
        // A session thread can finish before the posted departure handler
        // runs. Retain its ID for the final batch on that link.
        return pipe.done && pipe.output.empty() && !withdrawn.stop_requested();
    });
}
void BrokerSessions::reconnect(std::function<void()> wake, std::stop_token stop) {
    std::lock_guard lock(mutex);
    withdrawn = stop;
    for (auto &[id, pipe] : sessions) {
        std::lock_guard guard(pipe->mutex);
        pipe->wake_link = wake;
    }
}
std::vector<std::string> BrokerSessions::withdraw() {
    std::lock_guard lock(mutex);
    std::vector<std::string> ids;
    for (auto &[id, pipe] : sessions) {
        ids.push_back(id);
        pipe->abort();
    }
    return ids;
}
std::optional<BrokerSessions::Packet> BrokerSessions::next() {
    std::lock_guard lock(mutex);
    reap();
    for (auto &[id, pipe] : sessions) {
        std::lock_guard guard(pipe->mutex);
        if (!pipe->output.empty())
            return Packet{pipe, pipe->output.front()};
    }
    return {};
}
void BrokerSessions::receive(const Json &message) {
    std::lock_guard lock(mutex);
    auto found = sessions.find(message.at("session_id").get_ref<const std::string &>());
    if (found == sessions.end())
        return;
    if (message.at("type") == "session_ended")
        found->second->push(Json{{"type", "bye"}, {"reason", "connection_lost"}, {"message", ""}}.dump());
    else
        found->second->push(message.at("signal").dump());
}
std::optional<std::string> BrokerSessions::incoming(const Json &message, broker::Settings settings,
                                                     std::function<void()> wake, std::stop_token stop,
                                                     const Launch &launch, Run run) {
    auto &id = message.at("session_id").get_ref<const std::string &>();
    auto &client = message.at("client");
    auto &key = client.at("key").get_ref<const std::string &>();
    auto &name = client.at("account_name").get_ref<const std::string &>();
    if (id.empty() || id.size() > 256 || key.size() > 128 || name.size() > 512)
        return "Invalid broker invitation.";
    std::lock_guard lock(mutex);
    reap();
    if (sessions.contains(id))
        return {};
    if (sessions.size() >= 64 ||
        std::ranges::count_if(sessions, [](auto &entry) { return entry.second->waiting.load(); }) >= 8)
        return "The host is busy.";
    auto pipe = std::make_shared<BrokerPipe>(id, std::move(settings));
    pipe->wake_link = std::move(wake);
    sessions.emplace(id, pipe);
    desktoparc::worker::v1::BrokerAdmit admission;
    admission.set_session_id(id);
    admission.set_client_key(key);
    admission.set_account_name(name);
    launch([pipe, admission = std::move(admission), stop, run = std::move(run)]() mutable {
        try {
            handshake(*pipe, std::move(admission), stop, std::move(run));
        } catch (const Closed &) {
        } catch (...) {
            try {
                pipe->send(Json{{"type", "bye"}, {"reason", "error"},
                                {"message", "The host could not establish the session."}}.dump());
            } catch (const Closed &) {
            } catch (const std::length_error &) {
                // A full queue is itself a terminal failure for this session.
            }
        }
        pipe->finish();
    });
    return {};
}
} // namespace arc::direct
