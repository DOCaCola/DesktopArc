// SPDX-License-Identifier: MPL-2.0
#include "control_secrets.hpp"
#include "direct_transport.hpp"
#include "identity.hpp"
#include "signals.hpp"
#include "worker.pb.h"
#include <boost/asio/any_completion_handler.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/websocket.hpp>
#include <future>
#include <limits>
#include <map>
#include <set>
#include <utility>
#include <mutex>

namespace arc::direct {
namespace {
namespace rpc = desktoparc::worker::v1;
namespace asio = boost::asio;
namespace beast = boost::beast;
using namespace std::chrono_literals;
using Error = boost::system::error_code;
using Header = rpc::Header;
using Request = rpc::Request;
using Reply = rpc::Reply;
using Id = uint64_t;
void check(bool valid) {
    if (!valid)
        throw std::invalid_argument("invalid direct worker exchange");
}
TransportSocket::Departure departure(rpc::Departure reason) {
    auto signal = [](const char *name, const char *text) {
        return TransportSocket::Departure{
            wire::Json{{"type", "bye"}, {"reason", name}, {"message", text}}.dump()};
    };
    switch (reason) {
    case rpc::REPLACED:
        return signal("replaced", "Replaced by another connection from this device");
    case rpc::IDLE_TIMEOUT:
        return signal("idle_timeout", "The session was idle for too long");
    case rpc::HOST_SHUTDOWN:
        return signal("shutdown", "The host is shutting down");
    case rpc::BROKER_ACCOUNT_CHANGED:
        return signal("ended", "The host's account changed");
    case rpc::ACCESS_REMOVED:
        return signal("access_removed", "This device removed its access");
    case rpc::TIME_LIMIT:
        return signal("time_limit", "The session reached the time limit");
    default:
        throw std::invalid_argument("invalid session end reason");
    }
}
struct Pending {
    Id connection;
    std::promise<Reply> response;
    std::function<void(TransportSocket::Update)> sink;
    std::shared_ptr<BrokerPipe> admission;
};
// The read loop is the only consumer of replies. A slow TLS read leaves
// room for other connections to submit commands and receive decisions.
class Router {
    arc::ipc::WorkerChannel &channel;
    std::mutex mutex, writer;
    Id generation = 0, serial = 0, latest = 0;
    std::map<Id, Pending> waiting;
    std::map<Id, std::stop_source> live;
    std::map<Id, std::shared_ptr<BrokerPipe>> brokered;
    std::map<Id, std::function<void(std::string)>> feedback;
    using Sink = std::function<void(TransportSocket::Update)>;
    std::map<Id, Sink> updates;
    using Presence = std::function<void(rpc::BrokerPresence)>;
    std::map<Id, Presence> presence;
    void closed(Id id) {
        updates.erase(id);
        feedback.erase(id);
        presence.erase(id);
        brokered.erase(id);
        live.at(id).request_stop();
        live.erase(id);
        for (auto it = waiting.begin(); it != waiting.end();) {
            if (it->second.connection == id) {
                it->second.response.set_exception(std::make_exception_ptr(Terminated{}));
                it = waiting.erase(it);
            } else
                ++it;
        }
    }

  public:
    explicit Router(arc::ipc::WorkerChannel &channel) : channel(channel) {}
    void stop() {
        std::lock_guard lock(mutex);
        while (!live.empty())
            closed(live.begin()->first);
    }
    std::future<Reply> submit(Id id, Request request, bool forward = false,
                              std::shared_ptr<BrokerPipe> admission = {}) {
        std::optional<Wipe<std::string>> control;
        if (request.has_control())
            control.emplace(*request.mutable_control());
        std::future<Reply> result;
        {
            std::lock_guard serialize(writer);
            std::unique_lock lock(mutex);
            if (!live.contains(id))
                throw Terminated{};
            check(serial != std::numeric_limits<Id>::max());
            auto header = request.mutable_header();
            header->set_version(1);
            header->set_generation(generation);
            header->set_connection(id);
            header->set_request(++serial);
            auto packet = frame(request);
            std::optional<Wipe<std::string>> clear;
            if (control) {
                control.reset();
                clear.emplace(packet);
            }
            if (packet.size() > arc::ipc::worker_request_limit)
                throw std::length_error("worker command too large");
            auto sink = forward ? updates.at(id) : Sink{};
            auto pending = Pending{id, {}, std::move(sink), std::move(admission)};
            result = waiting.emplace(serial, std::move(pending)).first->second.response.get_future();
            lock.unlock();
            try {
                channel.send(packet, Clock::now() + 5s);
            } catch (...) {
                channel.interrupt();
                throw;
            }
        }
        return result;
    }
    Reply call(Id id, Request request, bool forward = false) {
        return submit(id, std::move(request), forward).get();
    }
    void close(Id id, bool ended = false, std::optional<unsigned> refused_major = {}) {
        Request request;
        auto close = request.mutable_close();
        close->set_ended(ended);
        if (refused_major)
            close->set_refused_major(*refused_major);
        try {
            check(call(id, std::move(request)).has_closed());
        } catch (const Terminated &) {
        }
    }
    void subscribe(Id id, std::function<void(std::string)> deliver) {
        std::lock_guard lock(mutex);
        if (!live.contains(id))
            throw Terminated{};
        if (deliver)
            feedback[id] = std::move(deliver);
        else
            feedback.erase(id);
    }
    std::stop_token close_token(Id id) {
        std::lock_guard lock(mutex);
        if (!live.contains(id))
            throw Terminated{};
        return live.at(id).get_token();
    }
    void subscribe_presence(Id id, Presence deliver) {
        std::lock_guard lock(mutex);
        if (!live.contains(id))
            throw Terminated{};
        presence[id] = std::move(deliver);
    }
    void subscribe_session(Id id, Sink deliver) {
        std::lock_guard lock(mutex);
        if (!live.contains(id))
            throw Terminated{};
        if (deliver)
            updates[id] = std::move(deliver);
        else
            updates.erase(id);
    }
    struct Open {
        Id id;
        std::optional<rpc::BrokerOpen> broker;
    };
    std::optional<Open> receive() {
        auto reply = unframe<Reply>(channel.receive_next(5s));
        auto &h = reply.header();
        std::unique_lock lock(mutex);
        auto id = h.connection();
        check(h.version() == 1 && h.generation() && id);
        if (!generation)
            generation = h.generation();
        check(generation == h.generation());
        if (!h.request() && (reply.has_direct_open() || reply.has_broker_open())) {
            check(id > latest);
            latest = id;
            live.try_emplace(id);
            Open open{id, {}};
            if (reply.has_broker_open())
                open.broker = std::move(*reply.mutable_broker_open());
            return open;
        }
        check(id <= latest);
        if (!live.contains(id)) {
            // A service-side close can cross the final write or close request.
            check(reply.has_closed());
            return {};
        }
        if (!h.request() && reply.has_departure() && brokered.contains(id)) {
            // A session can be asleep awaiting a renegotiation. End it here
            // even if the signaling link is down. Account withdrawal drains
            // all live and waiting sessions together on the old link.
            auto route = brokered.at(id);
            if (reply.departure() != rpc::BROKER_ACCOUNT_CHANGED)
                route->depart(departure(reply.departure()).signal);
            closed(id);
            return {};
        }
        if (!h.request() &&
            (reply.has_control() || reply.has_participant_pointer() || reply.has_departure() ||
             reply.has_media_ready() || reply.has_clipboard() || reply.has_files() || reply.has_reselect() ||
             reply.has_cursor() || reply.has_cursor_position())) {
            auto sink = updates.find(id);
            if (sink == updates.end())
                return {};
            auto deliver = sink->second;
            lock.unlock();
            if (reply.has_files()) {
                deliver(TransportSocket::Files{reply.files().grant(), std::move(*reply.mutable_files()->mutable_payload())});
            } else if (reply.has_clipboard()) {
                deliver(TransportSocket::Clipboard{std::move(*reply.mutable_clipboard())});
            } else if (reply.has_reselect()) {
                desktoparc::v1::DisplayRequest display;
                check(display.ParseFromString(reply.reselect()));
                deliver(std::move(display));
            } else if (reply.has_cursor()) {
                desktoparc::v1::CursorShape shape;
                check(shape.ParseFromString(reply.cursor()));
                deliver(std::move(shape));
            } else if (reply.has_cursor_position()) {
                desktoparc::v1::CursorPosition position;
                check(position.ParseFromString(reply.cursor_position()));
                deliver(position);
            } else if (reply.has_media_ready()) {
                deliver(TransportSocket::MediaReady{});
            } else if (reply.has_departure()) {
                deliver(departure(reply.departure()));
            } else if (reply.has_control()) {
                check(!reply.control().has_offer());
                for (auto &bytes : reply.control().messages()) {
                    desktoparc::v1::ControlMessage message;
                    check(message.ParseFromString(bytes));
                    deliver(std::move(message));
                }
            } else {
                desktoparc::v1::ParticipantPointer pointer;
                check(pointer.ParseFromString(reply.participant_pointer()));
                deliver(std::move(pointer));
            }
            return {};
        }
        if (!h.request() && reply.has_broker_presence()) {
            auto deliver = presence.at(id);
            lock.unlock();
            deliver(std::move(*reply.mutable_broker_presence()));
            return {};
        }
        if (!h.request() && reply.has_gamepad_feedback()) {
            auto sink = feedback.find(id);
            if (sink != feedback.end()) {
                auto deliver = sink->second;
                lock.unlock();
                deliver(std::move(*reply.mutable_gamepad_feedback()));
            }
            return {};
        }
        if (!h.request()) {
            check(reply.has_closed());
            closed(id);
            return {};
        }
        auto item = waiting.extract(h.request());
        check(!item.empty() && item.mapped().connection == id);
        if (reply.has_closed())
            closed(id);
        if (reply.has_broker_accepted()) {
            auto session = reply.broker_accepted().connection();
            check(session > latest);
            latest = session;
            live.try_emplace(session);
            check(bool(item.mapped().admission));
            brokered.emplace(session, std::move(item.mapped().admission));
        }
        auto &pending = item.mapped();
        if (pending.sink && reply.has_control()) {
            lock.unlock();
            for (auto &bytes : reply.control().messages()) {
                desktoparc::v1::ControlMessage message;
                check(message.ParseFromString(bytes));
                pending.sink(std::move(message));
            }
            reply.mutable_control()->clear_messages();
        }
        pending.response.set_value(std::move(reply));
        return {};
    }
};

// Boost.Beast stream backed by bounded plaintext requests. Preserve
// any bytes read ahead during the HTTP upgrade for the WebSocket parser.
// Writes finish in place. A read without data parks in resume_read until
// its owner has filled the buffer.
struct Plaintext {
    using executor_type = asio::io_context::executor_type;
    asio::io_context &io;
    Router &router;
    Id id;
    std::string data;
    size_t cursor = 0;
    std::future<Reply> pending{};
    asio::any_completion_handler<void()> resume_read{};
    // An expired wait or a failed media pump keeps the request outstanding,
    // so the final Bye check can still consume its reply.
    bool fill(Clock::time_point until, const std::function<void()> &progress = {}) {
        if (!pending.valid()) {
            Request request;
            request.mutable_direct_read();
            pending = router.submit(id, std::move(request));
        }
        // The pipe reader resolves requests independently. Pump only while
        // signaling waits, never while holding the router or writer lock.
        if (progress) {
            while (pending.wait_for(1ms) != std::future_status::ready)
                progress();
        } else if (until != Clock::time_point::max() &&
                   pending.wait_until(until) != std::future_status::ready) {
            return false;
        }
        auto reply = pending.get();
        if (reply.has_departure())
            throw departure(reply.departure());
        check(reply.has_direct_data() && !reply.direct_data().empty() &&
              reply.direct_data().size() <= arc::ipc::plaintext_limit);
        data = std::move(*reply.mutable_direct_data());
        cursor = 0;
        return true;
    }
    executor_type get_executor() noexcept { return io.get_executor(); }
    Reply call(Request request, bool forward = false) {
        auto reply = router.call(id, std::move(request), forward);
        if (reply.has_departure())
            throw departure(reply.departure());
        return reply;
    }
    template <class Buffers> size_t read_some(const Buffers &buffers, Error &ec) {
        ec.clear();
        if (!asio::buffer_size(buffers))
            return 0;
        if (cursor == data.size())
            fill(Clock::time_point::max());
        auto count = asio::buffer_copy(buffers, asio::buffer(data) + cursor);
        cursor += count;
        return count;
    }
    template <class Buffers> size_t read_some(const Buffers &buffers) {
        Error ec;
        return read_some(buffers, ec);
    }
    template <class Buffers> size_t write_some(const Buffers &buffers, Error &ec) {
        ec.clear();
        auto count = std::min(asio::buffer_size(buffers), arc::ipc::plaintext_limit);
        if (!count)
            return 0;
        Request request;
        auto out = request.mutable_direct_write();
        out->resize(count);
        asio::buffer_copy(asio::buffer(*out), buffers);
        check(call(std::move(request)).accepted());
        return count;
    }
    template <class Buffers> size_t write_some(const Buffers &buffers) {
        Error ec;
        return write_some(buffers, ec);
    }
    template <class Buffers, class Handler> void async_read_some(Buffers buffers, Handler handler) {
        auto complete = [this, buffers, handler = std::move(handler)]() mutable {
            Error ec;
            auto size = read_some(buffers, ec);
            std::move(handler)(ec, size);
        };
        if (cursor != data.size() || !asio::buffer_size(buffers))
            asio::post(io, std::move(complete));
        else
            resume_read = std::move(complete);
    }
    template <class Buffers, class Handler> void async_write_some(Buffers buffers, Handler handler) {
        asio::post(io, [this, buffers, handler = std::move(handler)]() mutable {
            Error ec;
            auto size = write_some(buffers, ec);
            std::move(handler)(ec, size);
        });
    }
};
void teardown(beast::role_type, Plaintext &stream, Error &ec) {
    stream.router.close(stream.id);
    ec.clear();
}
template <class Handler> void async_teardown(beast::role_type role, Plaintext &pipe, Handler handler) {
    asio::post(pipe.io, [role, &pipe, handler = std::move(handler)]() mutable {
        Error ec;
        teardown(role, pipe, ec);
        std::move(handler)(ec);
    });
}
void beast_close_socket(Plaintext &pipe) {
    pipe.router.close(pipe.id);
}
} // namespace

struct TransportSocket::Stream {
    asio::io_context io;
    beast::websocket::stream<Plaintext, false> ws;
    BrokerPipe *route = nullptr;
    std::stop_token stop;
    std::function<void(std::optional<std::string_view>)> candidate;
    std::string remote_sdp, signature, local_fingerprint;
    std::optional<identity::PublicKey> peer;
    std::optional<rpc::Offer> pending;
    uint64_t negotiation;
    bool answered = false, media_ready = false;
    beast::flat_buffer incoming;
    std::optional<Error> read_result;
    bool reading = false;
    // Finish signaling on the session thread, before the callback unwinds
    // and destroys its RTC connection. A read and a command can both be
    // interrupted by a service decision. A parked read permits this write.
    [[noreturn]] void finish(const Departure &end) {
        if (route)
            route->send(end.signal);
        else
            ws.write(asio::buffer(end.signal));
        auto &pipe = ws.next_layer();
        pipe.router.close(pipe.id);
        throw Terminated{};
    }
    [[noreturn]] void refuse(unsigned major, const desktoparc::v1::ErrorReport &report) {
        auto message = refusal(report);
        ws.write(asio::buffer(
            wire::Json{{"type", "bye"}, {"reason", report.update_side() + "_outdated"}, {"message", message}}
                .dump()));
        auto &pipe = ws.next_layer();
        pipe.router.close(pipe.id, false, major);
        throw std::runtime_error(message);
    }
    void check_end(const wire::Json &signal) {
        if (signal.at("type") == "bye") {
            auto &pipe = ws.next_layer();
            const auto &reason = signal.at("reason");
            pipe.router.close(pipe.id, reason != "connection_lost" && reason != "replaced");
            throw Terminated{};
        }
    }
    // One message can take several pipe reads. Its parser stays alive when
    // the time is up or the pump fails, and the next call continues it.
    std::optional<std::string> poll(Clock::time_point until, const std::function<void()> &progress = {}) try {
        if (route)
            return route->poll(until, stop, progress);
        if (!reading) {
            if (io.stopped())
                io.restart();
            reading = true;
            ws.async_read(incoming, [this](Error ec, size_t) { read_result = ec; });
        }
        auto &pipe = ws.next_layer();
        while (!read_result) {
            if (!pipe.resume_read) {
                // Nothing is left to run after an earlier failed exchange.
                check(io.run_one() != 0);
            } else if (pipe.fill(until, progress)) {
                std::exchange(pipe.resume_read, {})();
            } else {
                return {};
            }
        }
        if (*read_result)
            throw boost::system::system_error(*read_result);
        check(ws.got_text());
        reading = false;
        read_result.reset();
        auto text = beast::buffers_to_string(incoming.data());
        incoming.consume(incoming.size());
        return text;
    } catch (const Departure &end) {
        finish(end);
    }
    std::string receive(const std::function<void()> &progress = {}) {
        return poll(Clock::time_point::max(), progress).value();
    }
    Reply call(Request request, bool forward = false) try {
        return ws.next_layer().call(std::move(request), forward);
    } catch (const Departure &end) {
        finish(end);
    }
    void receive_candidate(const wire::Json &signal) {
        check(signal.at("type") == "candidate");
        if (candidate) {
            if (signal.contains("candidate") && !signal.at("candidate").is_null())
                candidate(signal.at("candidate").get_ref<const std::string &>());
            else
                candidate({});
        }
    }
    Stream(Router &router, const rpc::BrokerAccepted &permit, BrokerPipe &pipe, const rpc::BrokerAdmit &offer,
           std::string sdp)
        : ws(Plaintext{io, router, permit.connection(), {}}), route(&pipe),
          stop(router.close_token(permit.connection())), remote_sdp(std::move(sdp)), signature(offer.signature()),
          peer(identity::PublicKey::parse(offer.client_key())), negotiation(permit.negotiation()) {}
    Stream(Router &router, Id id) : ws(Plaintext{io, router, id, {}}) {
        ws.read_message_max(max_frame);
        ws.text(true);
        ws.accept();
        Request upgraded;
        upgraded.mutable_upgraded();
        check(call(std::move(upgraded)).accepted());
        auto greeting = wire::parse(wire::Link::Direct, receive());
        check(greeting.at("type") == "hello");
        auto key = greeting.at("device_key").get<std::string>();
        check(key.size() <= 128);
        peer = identity::PublicKey::parse(key);
        Request who;
        who.mutable_identify()->set_public_key(key);
        auto permit = call(std::move(who));
        check(permit.has_permit() && permit.permit().negotiation());
        negotiation = permit.permit().negotiation();
        auto text = receive();
        // The client sends its offer without waiting. Closing before it is
        // read would reset the connection and could lose the reason.
        auto major = greeting.at("protocol_major").get<unsigned>();
        if (auto report = check_version(major, 0))
            refuse(major, *report);
        auto offer = wire::parse(wire::Link::Direct, text);
        check(offer.at("type") == "offer");
        remote_sdp = offer.at("sdp").get<std::string>();
        signature = offer.at("signature").get<std::string>();
        identity::validate_dtls_fingerprint(identity::dtls_fingerprint(remote_sdp));
        // Reject untrusted network input here. The service independently
        // checks the same proof before it signs anything.
        check(signature.size() <= 128 &&
              peer->verify(identity::Proof::description(identity::Role::Client, remote_sdp), signature));
    }
};
TransportSocket::TransportSocket(std::unique_ptr<Stream> stream) : stream(std::move(stream)) {
}
TransportSocket::~TransportSocket() = default;
const broker::Settings *TransportSocket::broker_settings() const {
    return stream->route ? &stream->route->settings : nullptr;
}
void TransportSocket::on_candidate(std::function<void(std::optional<std::string_view>)> receive,
                                   std::function<void()> wake) {
    stream->candidate = std::move(receive);
    if (stream->route)
        stream->route->subscribe(std::move(wake));
}
std::string_view TransportSocket::offer() const {
    return stream->remote_sdp;
}
void TransportSocket::answer(std::string_view sdp) {
    check(stream->negotiation != 0 && sdp.size() <= max_frame);
    Request request;
    auto answer = request.mutable_answer();
    answer->set_negotiation(std::exchange(stream->negotiation, 0));
    answer->set_peer_fingerprint(std::string(identity::dtls_fingerprint(stream->remote_sdp)));
    answer->set_peer_signature(stream->signature);
    stream->local_fingerprint = identity::dtls_fingerprint(sdp);
    answer->set_local_fingerprint(stream->local_fingerprint);
    identity::validate_dtls_fingerprint(answer->local_fingerprint());
    auto decision = stream->call(std::move(request));
    check(decision.has_answer_signature());
    send(wire::Json{{"type", "answer"}, {"sdp", sdp}, {"signature", decision.answer_signature()}}.dump());
    stream->answered = true;
}
void TransportSocket::candidate(std::optional<std::string> line) {
    send(wire::Json{{"type", "candidate"}, {"candidate", line ? wire::Json(*line) : wire::Json(nullptr)}}.dump());
}
void TransportSocket::mapping_notice(bool renewal_failed, bool endpoint_changed) {
    Request request;
    auto notice = request.mutable_mapping_notice();
    notice->set_renewal_failed(renewal_failed);
    notice->set_endpoint_changed(endpoint_changed);
    check(stream->call(std::move(request)).accepted());
}
bool TransportSocket::files(std::string_view packet) {
    Request request;
    request.set_files(packet.data(), packet.size());
    auto reply = stream->call(std::move(request));
    check(reply.has_accepted() || reply.bulk_busy());
    return !reply.bulk_busy();
}
void TransportSocket::files_consumed(uint64_t grant) {
    Request request;
    request.set_files_consumed(grant);
    check(stream->call(std::move(request)).has_accepted());
}
bool TransportSocket::clipboard(std::string_view packet) {
    Request request;
    request.set_clipboard(packet.data(), packet.size());
    auto reply = stream->call(std::move(request));
    check(reply.has_accepted() || reply.bulk_busy());
    return !reply.bulk_busy();
}
void TransportSocket::clipboard_consumed() {
    Request request;
    request.set_clipboard_consumed(true);
    check(stream->call(std::move(request)).has_accepted());
}
bool TransportSocket::offer_pending() const {
    return stream->pending.has_value();
}
std::vector<desktoparc::v1::ControlMessage> TransportSocket::resume_display(bool forward) {
    return control(nullptr, forward);
}
std::string TransportSocket::negotiate(std::string_view sdp, const std::function<void()> &progress) {
    check(offer_pending() && sdp.size() <= max_frame &&
          identity::dtls_fingerprint(sdp) == stream->local_fingerprint);
    auto permit = std::move(stream->pending.value());
    stream->pending.reset();
    send(wire::Json{{"type", "offer"}, {"sdp", sdp}, {"signature", permit.signature()}}.dump());
    auto answer = wire::parse(wire::Link::Direct, stream->receive(progress));
    while (answer.at("type") == "candidate") {
        stream->receive_candidate(answer);
        answer = wire::parse(wire::Link::Direct, stream->receive(progress));
    }
    stream->check_end(answer);
    check(answer.at("type") == "answer");
    auto remote = answer.at("sdp").get<std::string>();
    auto fingerprint = identity::dtls_fingerprint(remote);
    auto signature = answer.at("signature").get<std::string>();
    check(fingerprint == identity::dtls_fingerprint(stream->remote_sdp) && signature.size() <= 128 &&
          stream->peer->verify(identity::Proof::description(identity::Role::Client, remote), signature));
    Request request;
    auto proof = request.mutable_confirm();
    proof->set_negotiation(permit.negotiation());
    proof->set_peer_fingerprint(std::string(fingerprint));
    proof->set_peer_signature(std::move(signature));
    check(stream->call(std::move(request)).accepted());
    stream->media_ready = true;
    return remote;
}
void TransportSocket::check_signaling(std::chrono::milliseconds timeout) {
    auto text = stream->poll(Clock::now() + timeout);
    if (!text)
        return;
    auto signal = wire::parse(wire::Link::Direct, *text);
    stream->check_end(signal);
    stream->receive_candidate(signal);
}
std::string TransportSocket::receive() {
    return stream->receive();
}
void TransportSocket::send(std::string_view message) {
    if (message.size() > max_frame)
        throw std::length_error("direct signal too large");
    if (stream->route)
        stream->route->send(message);
    else
        stream->ws.write(asio::buffer(message.data(), message.size()));
}
std::vector<desktoparc::v1::ControlMessage>
TransportSocket::control(const desktoparc::v1::ControlMessage &message) {
    return control(&message, false);
}
void TransportSocket::forward_control(const desktoparc::v1::ControlMessage &message) {
    control(&message, true);
}
std::vector<desktoparc::v1::ControlMessage>
TransportSocket::control(const desktoparc::v1::ControlMessage *message, bool forward) {
    Request request;
    check(stream->answered && !offer_pending());
    if (message) {
        auto size = message->ByteSizeLong();
        check(size && size <= 64 * 1024);
        check(message->SerializeToString(request.mutable_control()));
    } else {
        request.mutable_resume_display();
    }
    auto reply = stream->call(std::move(request), forward);
    check(reply.has_control());
    if (reply.control().has_offer()) {
        check(!offer_pending() && reply.control().offer().negotiation());
        stream->pending = std::move(*reply.mutable_control()->mutable_offer());
    }
    std::vector<desktoparc::v1::ControlMessage> result;
    for (auto &bytes : reply.control().messages())
        check(result.emplace_back().ParseFromString(bytes));
    return result;
}
bool TransportSocket::video_feedback(uint8_t display, bool keyframe, uint32_t bitrate_kbps, bool paused,
                                     std::chrono::milliseconds rtt, float loss, double reserve) {
    Request request;
    auto feedback = request.mutable_video_feedback();
    feedback->set_display(display);
    feedback->set_keyframe(keyframe);
    feedback->set_bitrate_kbps(bitrate_kbps);
    feedback->set_paused(paused);
    feedback->set_round_trip_us(uint32_t(std::chrono::duration_cast<std::chrono::microseconds>(rtt).count()));
    feedback->set_loss_fraction(loss);
    feedback->set_reserve(reserve);
    auto reply = stream->call(std::move(request));
    check(reply.has_accepted());
    return reply.accepted();
}
bool TransportSocket::microphone(std::span<const std::byte> packet) {
    check(stream->answered && !packet.empty() && packet.size() <= arc::ipc::microphone_packet_limit);
    Request request;
    request.set_microphone_packet(packet.data(), packet.size());
    auto reply = stream->call(std::move(request));
    check(reply.has_accepted());
    return reply.accepted();
}
bool TransportSocket::input(std::span<const uint8_t> bytes) {
    Request request;
    check(stream->answered && bytes.size() <= 64 * 1024);
    InputBatch::decode(bytes);
    request.set_input(bytes.data(), bytes.size());
    auto reply = stream->call(std::move(request));
    check(reply.has_accepted());
    return reply.accepted();
}
std::stop_token TransportSocket::closed() const {
    auto &pipe = stream->ws.next_layer();
    return pipe.router.close_token(pipe.id);
}
void TransportSocket::on_session_update(std::function<void(Update)> deliver) {
    auto &pipe = stream->ws.next_layer();
    pipe.router.subscribe_session(pipe.id, std::move(deliver));
}
bool TransportSocket::presence(const desktoparc::v1::PresencePointer &pointer) {
    check(stream->answered);
    Request request;
    request.set_presence(pointer.SerializeAsString());
    auto reply = stream->call(std::move(request));
    check(reply.has_accepted());
    return reply.accepted();
}
void TransportSocket::on_gamepad_feedback(std::function<void(std::string)> deliver) {
    auto &pipe = stream->ws.next_layer();
    pipe.router.subscribe(pipe.id, std::move(deliver));
}
std::optional<desktoparc::v1::ControlMessage> TransportSocket::gamepad(std::string_view packet) {
    desktoparc::v1::GamepadMessage message;
    check(stream->answered && packet.size() <= 64 * 1024 &&
          message.ParseFromArray(packet.data(), int(packet.size())) && message.has_state());
    Request request;
    request.set_gamepad_state(packet.data(), packet.size());
    auto reply = stream->call(std::move(request));
    if (reply.has_accepted())
        return {};
    desktoparc::v1::ControlMessage result;
    check(reply.has_control() && reply.control().messages_size() == 1 &&
          result.ParseFromString(reply.control().messages(0)) && result.has_gamepad_status());
    return result;
}
bool TransportSocket::media(const std::function<void(arc::ipc::Frame)> &consume,
                            const std::function<void()> &between_chunks, bool audio_only) {
    using namespace arc::ipc;
    check(stream->media_ready && !offer_pending());
    Frame record{};
    size_t total = 0;
    do {
        Request request;
        request.mutable_read_media()->set_audio_only(audio_only);
        auto reply = stream->call(std::move(request));
        if (reply.has_media_failure()) {
            check(!total);
            if (reply.media_failure() == rpc::MEDIA_OVERRUN)
                throw std::runtime_error("viewer media queue full");
            check(reply.media_failure() == rpc::AGENT_STOPPED);
            throw std::runtime_error("console agent stopped");
        }
        check(reply.has_media());
        auto &chunk = reply.media();
        check(chunk.offset() == record.data.size());
        if (!total) {
            total = chunk.total();
            if (!total) {
                check(chunk.payload().empty());
                return false;
            }
            check(total <= media_window && chunk.kind() >= unsigned(arc::ipc::Kind::Video) &&
                  chunk.kind() <= unsigned(arc::ipc::Kind::AudioFormat) && chunk.display() <= 255 &&
                  chunk.codec() <= 255);
            record.kind = static_cast<arc::ipc::Kind>(chunk.kind());
            record.display = uint8_t(chunk.display());
            record.codec = uint8_t(chunk.codec());
            record.keyframe = chunk.keyframe();
            record.capture_us = chunk.capture_us();
            record.encode_start_us = chunk.encode_start_us();
            record.encode_end_us = chunk.encode_end_us();
            record.stream_id = chunk.stream_id();
            record.data.reserve(total);
        }
        check(chunk.total() == total && !chunk.payload().empty() &&
              chunk.payload().size() <= std::min(media_chunk_limit, total - record.data.size()));
        auto &bytes = chunk.payload();
        record.data.insert(record.data.end(), bytes.begin(), bytes.end());
        if (between_chunks && record.data.size() < total)
            between_chunks();
    } while (record.data.size() < total);
    consume(std::move(record));
    Request receipt;
    receipt.set_media_consumed(static_cast<uint32_t>(total));
    check(stream->call(std::move(receipt)).accepted());
    return true;
}
namespace {
void broker_dial(Router &router, Id id, const rpc::BrokerOpen &target, const Transport::Broker &dial,
                 BrokerSessions &sessions, BrokerSessions::Launch launch, BrokerSessions::Run run) {
    check(bool(dial));
    auto authenticate = [&router, id](const broker::Address &target, broker::View nonce) {
        Request request;
        auto proof = request.mutable_broker_challenge();
        proof->set_role(rpc::BrokerChallenge::HOST);
        proof->set_protocol_major(protocol_major);
        proof->set_origin(target.origin);
        proof->set_nonce(nonce.data(), nonce.size());
        auto reply = router.call(id, std::move(request));
        if (reply.has_closed())
            throw Terminated{};
        check(reply.has_broker_authentication());
        return wire::parse(wire::Link::ToBroker, reply.broker_authentication());
    };
    auto report = [&](rpc::BrokerEvent::Kind kind, std::string device) {
        Request request;
        auto event = request.mutable_broker_event();
        event->set_kind(kind);
        event->set_device_id(std::move(device));
        auto reply = router.call(id, std::move(request));
        if (reply.has_closed())
            throw Terminated{};
        check(reply.has_broker_snapshot());
        return std::move(*reply.mutable_broker_snapshot());
    };
    dial(target, {sessions, std::move(launch), std::move(run), authenticate, report,
                  [&](auto deliver) { router.subscribe_presence(id, std::move(deliver)); }},
         router.close_token(id));
}
} // namespace

void Transport::run(arc::ipc::WorkerChannel &channel, Session session, Failure fail, Broker dial) {
    Router router(channel);
    // Join dialers before sessions, and sessions before destroying the router.
    // Only the reader creates a new registry, once per account configuration.
    std::mutex jobs_mutex;
    std::vector<std::future<void>> jobs;
    auto launch = [&](std::function<void()> job) {
        std::lock_guard lock(jobs_mutex);
        std::erase_if(jobs, [](auto &task) { return task.wait_for(0s) == std::future_status::ready; });
        jobs.push_back(std::async(std::launch::async, std::move(job)));
    };
    Id configuration = 0;
    std::shared_ptr<BrokerSessions> sessions;
    std::vector<std::future<void>> handlers;
    try {
        for (;;) {
            auto open = router.receive();
            if (!open)
                continue;
            std::erase_if(handlers, [](auto &handler) {
                if (handler.wait_for(0s) != std::future_status::ready)
                    return false;
                handler.get();
                return true;
            });
            // Broker DNS, proxy and WebSocket I/O never run on the pipe reader
            // or on a direct session thread.
            if (open->broker) {
                if (!sessions || configuration != open->broker->configuration()) {
                    configuration = open->broker->configuration();
                    sessions = std::make_shared<BrokerSessions>();
                }
                auto run = [&, sessions, key = open->id, target = std::move(*open->broker)] {
                    auto admit = [&, key](BrokerPipe &pipe, rpc::BrokerAdmit offer, std::string sdp) {
                        Request request;
                        *request.mutable_broker_admit() = offer;
                        auto decision = router.submit(key, std::move(request), false, pipe.shared_from_this()).get();
                        check(decision.has_broker_accepted());
                        auto &permit = decision.broker_accepted();
                        pipe.waiting = false;
                        try {
                            TransportSocket socket(std::make_unique<TransportSocket::Stream>(
                                router, permit, pipe, offer, std::move(sdp)));
                            session(socket);
                        } catch (const Terminated &) {
                            return;
                        } catch (...) {
                            router.close(permit.connection());
                            throw;
                        }
                        router.close(permit.connection());
                    };
                    try {
                        broker_dial(router, key, target, dial, *sessions, launch, std::move(admit));
                    } catch (const Terminated &) {
                        return;
                    } catch (...) {
                        fail(std::current_exception());
                    }
                    router.close(key);
                };
                handlers.push_back(std::async(std::launch::async, std::move(run)));
                continue;
            }
            handlers.push_back(std::async(std::launch::async, [&, key = open->id] {
                try {
                    TransportSocket socket(std::make_unique<TransportSocket::Stream>(router, key));
                    // The last TLS write may cross a failed RTC send, peer
                    // state transition or normal channel close. Keep the
                    // signaling reader alive through all three exits.
                    std::exception_ptr failure;
                    try {
                        session(socket);
                    } catch (const Terminated &) {
                        return;
                    } catch (...) {
                        failure = std::current_exception();
                    }
                    if (socket.stream->answered)
                        socket.check_signaling(150ms);
                    if (failure)
                        std::rethrow_exception(failure);
                } catch (const Terminated &) {
                    return;
                } catch (...) {
                    fail(std::current_exception());
                }
                router.close(key);
            }));
        }
    } catch (...) {
        router.stop();
        throw;
    }
}
} // namespace arc::direct
