// SPDX-License-Identifier: MPL-2.0
#include "stream_session.hpp"
#include "broker_session.hpp"
#include "client_login.hpp"
#include "session_end.hpp"
#include "build_info.hpp"
#include "channels.hpp"
#include "ice.hpp"
#include "signals.hpp"
#include "socket.hpp"
#include "media_tracks.hpp"
#include "direct_input.hpp"
#include "sharing.hpp"
#include "preferences.hpp"
#include <atomic>
#include <boost/asio/connect.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ssl/error.hpp>
#include <condition_variable>
#include <exception>
#include <future>
#include <thread>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
namespace arc::client {
ArcSessionEnd end_reason(std::string_view reason) {
    if (reason == "ended")
        return ARC_ENDED_BY_HOST;
    if (reason == "busy")
        return ARC_HOST_BUSY;
    if (reason == "replaced")
        return ARC_REPLACED;
    if (reason == "shutdown")
        return ARC_HOST_SHUTDOWN;
    if (reason == "connection_lost")
        return ARC_CONNECTION_LOST;
    if (reason == "client_outdated")
        return ARC_CLIENT_OUTDATED;
    if (reason == "host_outdated")
        return ARC_HOST_OUTDATED;
    if (reason == "access_removed")
        return ARC_ACCESS_REMOVED;
    if (reason == "idle_timeout")
        return ARC_SESSION_IDLE_TIMEOUT;
    if (reason == "time_limit")
        return ARC_SESSION_TIME_LIMIT;
    if (reason == "error")
        return ARC_SESSION_FAILED;
    throw std::invalid_argument("unknown host disconnect reason");
}
namespace {
using namespace std::chrono_literals;
namespace pb = desktoparc::v1;
using direct::Tcp;
using identity::Role;
using Deadline = Clock::time_point;
using Lost = BrokerSessionLost;
// Only a transport interruption is resumable. A host Bye, an invalid
// signature, a changed identity or a sign-in refusal ends the session.
bool lost_connection(const boost::system::error_code &error) {
    namespace io = boost::asio;
    return error == io::error::eof || error == io::ssl::error::stream_truncated ||
           error == io::error::broken_pipe || error == io::error::connection_reset ||
           error == io::error::connection_aborted || error == io::error::connection_refused ||
           error == io::error::host_unreachable || error == io::error::network_unreachable ||
           error == io::error::timed_out;
}
struct Resume {
    std::optional<identity::Device> key;
    std::optional<uint64_t> instance;
    std::string token;
    Deadline until = Deadline::max();
    unsigned failures = 0;
    bool reported_login = false, display_selected = false;
    bool retry(std::stop_token stop) {
        if (token.empty())
            return false;
        if (until == Deadline::max()) {
            until = Clock::now() + 60s;
            return true;
        }
        constexpr std::array delays{1s, 2s, 4s, 5s};
        auto delay = delays[std::min<size_t>(failures++, delays.size() - 1)];
        if (Clock::now() + delay >= until)
            return false;
        std::mutex mutex;
        std::unique_lock lock(mutex);
        std::condition_variable_any changed;
        changed.wait_for(lock, stop, delay, [] { return false; });
        return !stop.stop_requested() && Clock::now() < until;
    }
};
Tcp::socket dial(boost::asio::io_context &loop, const std::string &host, uint16_t port, Deadline deadline) {
    Tcp::resolver resolver(loop);
    Tcp::socket socket(loop);
    std::optional<boost::system::error_code> status;
    resolver.async_resolve(host, std::to_string(port), [&](auto error, auto endpoints) {
        if (error) {
            status = error;
            return;
        }
        boost::asio::async_connect(socket, endpoints, [&](auto error, auto) { status = error; });
    });
    loop.run_until(deadline);
    if (!status)
        throw Lost("session connection timeout");
    if (*status)
        throw boost::system::system_error(*status);
    return socket;
}
// The main thread moves the socket into the TLS stream. A duplicate handle
// keeps interruption independent of the lifetime of the moved socket.
class DeadlineGuard {
    struct Handle {
#ifdef _WIN32
        SOCKET fd;
        explicit Handle(SOCKET socket) {
            WSAPROTOCOL_INFOW info{};
            if (WSADuplicateSocketW(socket, GetCurrentProcessId(), &info))
                throw std::system_error(WSAGetLastError(), std::system_category(), "duplicating socket");
            fd = WSASocketW(FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, &info, 0,
                            WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
            if (fd == INVALID_SOCKET)
                throw std::system_error(WSAGetLastError(), std::system_category(), "opening duplicate socket");
        }
        ~Handle() { closesocket(fd); }
        void interrupt() const { ::shutdown(fd, SD_BOTH); }
#else
        int fd;
        explicit Handle(int socket) : fd(fcntl(socket, F_DUPFD_CLOEXEC, 0)) {
            if (fd < 0)
                throw std::system_error(errno, std::generic_category(), "duplicating socket");
        }
        ~Handle() { ::close(fd); }
        void interrupt() const { ::shutdown(fd, SHUT_RDWR); }
#endif
    } handle;
    std::mutex mutex;
    std::condition_variable_any changed;
    std::jthread timer;
    std::optional<std::stop_callback<std::function<void()>>> cancel;

  public:
    DeadlineGuard(Tcp::socket::native_handle_type fd, Deadline deadline)
        : handle(fd), timer([this, deadline](std::stop_token stop) {
              std::unique_lock lock(mutex);
              changed.wait_until(lock, stop, deadline, [] { return false; });
              if (!stop.stop_requested())
                  interrupt();
          }) {}
    void connected() { timer.request_stop(); }
    void cancel_on(std::stop_token stop) { cancel.emplace(stop, [this] { interrupt(); }); }
    void signed_in() { cancel.reset(); }
    void interrupt() const { handle.interrupt(); }
};
struct Unconfirmed {
    identity::Fingerprint pin;
};
// Keep RTC, the channels and the reader alive until the session knows
// whether it is leaving or resuming. Only the reader can answer offers.
struct Signals {
    std::stop_source stop;
    std::future<void> task;
    std::atomic_bool media_requested = false;
    bool signed_in = false;
    bool peer_ended = false;
    void finish(direct::Socket &socket, DeadlineGuard *guard, std::string_view reason, bool cancel) {
        const auto until = Clock::now() + 1s;
        stop.request_stop();
        if (cancel || task.wait_until(until) != std::future_status::ready)
            guard->interrupt();
        task.get();
        if (!cancel && !peer_ended && Clock::now() < until) {
            // The reader has returned. A socket write can no longer race
            // an answer. A pending asynchronous read uses the same executor.
            try {
                socket.send_final(wire::Json{{"type", "bye"}, {"reason", reason}, {"message", ""}}.dump(), until);
            } catch (const boost::system::system_error &) {
                // A failed final write must not replace the session result.
            }
        }
        guard->interrupt();
    }
    void finish(BrokerSession &socket, DeadlineGuard *, std::string_view reason, bool cancel) {
        stop.request_stop();
        task.get();
        socket.finish(reason, !cancel);
    }
};
template <class Link>
void signaling(Link &socket, rtc::PeerConnection &connection, direct::Peer host, const identity::Device &key,
               Signals &signals, MediaTracks *tracks, SessionWake &wake) {
    bool answered = false;
    ice::RemoteCandidates candidates(connection);
    while (auto signal = socket.receive(signals.stop.get_token())) {
        auto &text = *signal;
        wire::Json msg = wire::parse(wire::Link::Direct, text);
        auto &type = msg.at("type");
        if (type == "answer" && !answered) {
            auto sdp = host.verify(direct::Kind::Answer, text);
            candidates.install(rtc::Description(sdp, rtc::Description::Type::Answer));
            answered = true;
        } else if (type == "offer" && answered && signals.media_requested.load()) {
            auto sdp = host.verify(direct::Kind::Offer, text);
            candidates.install(rtc::Description(sdp, rtc::Description::Type::Offer));
            tracks->negotiate(connection.remoteDescription().value());
            connection.setLocalDescription(rtc::Description::Type::Answer);
            wake.notify();
            socket.send(direct::sign(key, Role::Client, direct::Kind::Answer,
                                     std::string(connection.localDescription().value())));
        } else if (type == "candidate") {
            if (!msg.contains("candidate") || msg.at("candidate").is_null())
                candidates.receive(std::nullopt);
            else
                candidates.receive(msg.at("candidate").get_ref<const std::string &>());
        } else if (type == "bye") {
            signals.peer_ended = true;
            auto reason = end_reason(msg.at("reason").get_ref<const std::string &>());
            auto message = msg.at("message").get<std::string>();
            if (reason == ARC_CONNECTION_LOST)
                throw Lost(message);
            throw SessionEnded(reason, message);
        } else
            throw std::runtime_error("unexpected probe signal");
    }
}
pb::ControlMessage greeting(bool video, const SessionConfig &config) {
    pb::ControlMessage message;
    auto hello = message.mutable_hello();
    if (config.capabilities)
        *hello = *config.capabilities;
    hello->set_protocol_major(protocol_major);
    hello->set_protocol_minor(protocol_minor);
    hello->set_device_name(config.device_name);
    // The compressed-frame probe accepts every parser format. The app supplies its actual decoders.
    if (video && !config.capabilities)
        for (auto codec : {pb::CODEC_H264, pb::CODEC_HEVC, pb::CODEC_AV1}) {
            auto cap = hello->add_codecs();
            cap->set_codec(codec);
            cap->set_chroma(pb::CHROMA_FORMAT_420);
            cap->set_bit_depth(8);
            cap->set_max_width(4096);
            cap->set_max_height(4096);
            cap->set_max_frame_rate(60);
        }
    hello->set_app_version(std::string(version));
#ifdef __APPLE__
    if (!config.capabilities)
        hello->set_platform(pb::PLATFORM_MACOS);
#endif
    return message;
}
// Only consent persists across reconnects. A new transport must have both
// fresh input ownership and a negotiated microphone route before capture.
class Microphone {
    Media &media;
    Preferences &preferences;
    SessionEvents *events;
    std::shared_ptr<SessionWake> wake;
    bool active = false;

    void capture(bool enabled) {
        media.microphone(enabled ? wake : nullptr);
        active = enabled;
        if (events)
            events->microphone_sending(active);
    }

  public:
    Microphone(Media &media, Preferences &preferences, SessionEvents *events,
               std::shared_ptr<SessionWake> wake)
        : media(media), preferences(preferences), events(events), wake(std::move(wake)) {}
    ~Microphone() {
        if (active)
            capture(false);
    }
    void sync(bool owns_input, bool ready, MediaTracks &tracks, const auto &send) {
        bool wanted = preferences.microphone();
        bool enabled = wanted && owns_input && ready;
        tracks.service_microphone(enabled);
        if (enabled == active)
            return;
        // The host stops the cable itself when ownership is revoked.
        if (enabled || owns_input || !wanted) {
            pb::ControlMessage message;
            message.mutable_microphone()->set_on(enabled);
            send(message);
        }
        capture(enabled);
    }
    void flush(MediaTracks &tracks) {
        for (auto &packet : media.drain())
            tracks.send_microphone(packet.data);
    }
};
std::optional<Route> selected_route(rtc::PeerConnection &connection) {
    using Candidate = rtc::Candidate;
    using Server = rtc::IceServer;
    Candidate local, remote;
    if (!connection.getSelectedCandidatePair(&local, &remote) || !local.address() || !remote.address() ||
        !local.port() || !remote.port() || local.transportType() == Candidate::TransportType::Unknown)
        return {};
    auto endpoint = [](std::string address, uint16_t port) {
        if (address.find(':') != std::string::npos && !address.starts_with('['))
            address = "[" + address + "]";
        return address + ":" + std::to_string(port);
    };
    Route route{endpoint(*local.address(), *local.port()),
                endpoint(*remote.address(), *remote.port()),
                local.transportType() == Candidate::TransportType::Udp ? "udp" : "tcp",
                local.type() == Candidate::Type::Relayed,
                {},
                {}};
    if (route.relayed) {
        // ICE exposes the allocated endpoint, but no server index. Only
        // attribute a relay when the configured server is unambiguous.
        const Server *only = nullptr;
        for (auto &server : connection.config()->iceServers) {
            if (server.type != Server::Type::Turn)
                continue;
            if (only)
                return route;
            only = &server;
        }
        if (only) {
            const bool tls = only->relayType == Server::RelayType::TurnTls;
            const bool udp = only->relayType == Server::RelayType::TurnUdp;
            route.relay_protocol = tls ? "tls" : udp ? "udp" : "tcp";
            route.server = (tls ? "turns:" : "turn:") + endpoint(only->hostname, only->port) +
                           (udp ? "?transport=udp" : "?transport=tcp");
        }
    }
    return route;
}
template <class Message, class Handler> bool receive_update(const Channels &streams, size_t index, Handler handler) {
    auto &channel = *streams[index];
    auto packet = channel.receive();
    if (!packet)
        return false;
    auto bytes = std::get_if<rtc::binary>(&*packet);
    Message value;
    if (!bytes || bytes->size() > channels[index].max_message ||
        !value.ParseFromArray(bytes->data(), static_cast<int>(bytes->size())))
        throw std::runtime_error("invalid host data on " + channel.label());
    handler(std::move(value));
    return true;
}
// The host keeps the original display numbers when only some encoders
// start. The decoder and its window use consecutive slots in layout order.
struct DisplayLayout {
    std::vector<uint8_t> host;
    std::bitset<max_displays> host_paused;
    void assign(pb::DisplayStatus &status) {
        host.clear();
        for (auto &stream : *status.mutable_displays()) {
            auto id = stream.display();
            stream.set_display(uint32_t(host.size()));
            host.push_back(uint8_t(id));
        }
    }
    // A window can keep its pause while its host display number changes.
    void sync_pauses(std::bitset<max_displays> paused, const auto &send) {
        std::bitset<max_displays> next;
        for (size_t i = 0; i < host.size(); ++i)
            next.set(host[i], paused.test(i));
        if (next == host_paused)
            return;
        for (uint32_t id = 0; id < max_displays; ++id) {
            if (next.test(id) == host_paused.test(id))
                continue;
            pb::ControlMessage request;
            request.mutable_video_pause()->set_display(id);
            request.mutable_video_pause()->set_paused(next.test(id));
            send(request);
        }
        host_paused = next;
    }
    bool local(auto &message) const {
        auto it = std::ranges::find(host, message.display());
        if (it == host.end())
            return false;
        message.set_display(uint32_t(it - host.begin()));
        return true;
    }
};
bool receive_pointers(const Channels &channels, const Participants &participants, SessionEvents *events,
                      const DisplayLayout &layout) {
    auto valid = [&](auto &point) {
        return layout.local(point) && point.x() <= UINT16_MAX && point.y() <= UINT16_MAX;
    };
    bool read = receive_update<pb::CursorMessage>(channels, 4, [&](auto message) {
        if (events && (message.has_shape_hash() || (message.has_shape() && valid_shape(message.shape()))))
            events->host_update(std::move(message));
    });
    read |= receive_update<pb::CursorPosition>(channels, 5, [&](auto position) {
        if (events && valid(position)) {
            position.set_visible(position.visible() && !position.suppressed());
            events->host_update(std::move(position));
        }
    });
    read |= receive_update<pb::ParticipantPointer>(channels, 6, [&](auto pointer) {
        if (events && valid(pointer) && participants.includes(pointer.participant()))
            events->host_update(std::move(pointer));
    });
    return read;
}
template <class Link>
ProbeResult exchange(Link &link, rtc::PeerConnection &connection, Channels &channels,
                     std::optional<MediaTracks> &video, Signals &signals, const SessionConfig &config,
                     Media *media, std::stop_token stop, DirectInput *input, Resume &resume,
                     DeadlineGuard *guard, Deadline deadline, const std::shared_ptr<SessionWake> &wake) {
    auto peer = link.host_key();
    auto &key = *resume.key;
    const bool resuming = !resume.token.empty();
    auto &media_requested = signals.media_requested;
    auto control = channels.front();
    auto notify = [wake] { wake->notify(); };
    control->onOpen(notify);
    control->onClosed(notify);
    auto last_data = std::make_shared<std::atomic<Deadline>>(Clock::now());
    auto arrived = [wake, last_data] {
        last_data->store(Clock::now(), std::memory_order_relaxed);
        wake->notify();
    };
    control->onAvailable(arrived);
    auto gamepad = channels[3];
    if (input)
        for (auto index : {3, 4, 5, 6})
            channels[index]->onAvailable(arrived);
    if (config.sharing)
        for (auto index : {7, 9}) {
            channels[index]->onOpen(notify);
            channels[index]->onAvailable(arrived);
            channels[index]->onClosed(notify);
        }
    for (auto &channel : channels)
        channel->onBufferedAmountLow(notify);
    connection.setLocalDescription(rtc::Description::Type::Offer);
    bool listening = false;
    DisplayLayout layout;
    std::bitset<max_displays> starting;
    auto check = [&] {
        if (stop.stop_requested())
            throw std::runtime_error("session stopped");
        if (Clock::now() >= deadline)
            throw Lost("session connection timeout");
        if (control->isClosed() || connection.state() == rtc::PeerConnection::State::Failed) {
            // SCTP teardown can arrive before the host's final signaling
            // message. Honor its reason before considering a reconnect.
            // A live but silent signaling service must not stall recovery.
            if (listening) {
                auto until = std::min(deadline, Clock::now() + 1s);
                while (!stop.stop_requested() && Clock::now() < until && wake->wait(until)) {
                }
            }
            throw Lost("control channel closed");
        }
    };
    while (connection.gatheringState() != rtc::PeerConnection::GatheringState::Complete) {
        check();
        wake->wait(deadline);
    }
    link.send(direct::hello(key, config.device_name));
    link.send(direct::sign(key, Role::Client, direct::Kind::Offer,
                           std::string(connection.localDescription().value())));
    signals.task = std::async(std::launch::async, [&, peer] {
        try {
            signaling(link, connection, direct::Peer::host(peer), key, signals, video ? &*video : nullptr, *wake);
        } catch (...) {
            wake->fail(std::current_exception());
        }
    });
    listening = true;
    while (!control->isOpen()) {
        check();
        wake->wait(deadline);
    }
    connection.onSctpWritable(notify);
    ChannelWriter writer(connection, channels);
    Participants participants;
    HostActivity activity(Clock::now());
    LogRequest requested_logs;
    auto next_share = Deadline::min();
    std::optional<SharingRun> sharing;
    auto send = [&](const pb::ControlMessage &message) {
        if (writer.submit("control", message.SerializeAsString(), Clock::now()) != Admission::Accepted)
            throw std::runtime_error("control queue full");
        writer.flush(Clock::now());
    };
    auto settings_message = [&] {
        pb::ControlMessage message;
        auto settings = message.mutable_stream_settings();
        if (config.preferences) {
            auto snapshot = config.preferences->take();
            media->set_playout(snapshot.sync_ms, snapshot.low_latency);
            *settings = std::move(snapshot.settings);
        } else {
            settings->set_bandwidth_mode(pb::BANDWIDTH_MODE_AUTOMATIC);
            settings->set_quality(pb::QUALITY_PREFERENCE_BALANCED);
            settings->set_audio_enabled(input != nullptr);
        }
        return message;
    };
    bool offered = false, requested = false, streaming = false;
    bool interrupted = false;
    std::string agent_notice;
    auto input_mode = DirectInput::Mode::Waiting;
    auto request_displays = [&] {
        pb::ControlMessage message;
        auto request = message.mutable_display_request();
        if (config.preferences)
            *request = config.preferences->take_displays(!requested);
        else
            request->set_mode(pb::DISPLAY_MODE_HOST_DISPLAYS);
        if (!streaming && !interrupted && deadline == Deadline::max())
            deadline = Clock::now() + config.timeout;
        if (!streaming) {
            // The request numbers displays in selection order, independently
            // of the monitor indices. No indices selects one primary display.
            auto count = request->mode() == pb::DISPLAY_MODE_HOST_DISPLAYS
                             ? std::max(1, request->host_monitor_indexes_size())
                             : request->virtual_displays_size();
            starting.reset();
            for (int id = 0; id < count; ++id)
                starting.set(id);
        }
        requested = true;
        media_requested = true;
        resume.display_selected = true;
        send(message);
    };
    std::optional<Microphone> microphone;
    if (input && config.preferences)
        microphone.emplace(*media, *config.preferences, config.events, wake);
    std::optional<std::string> pending_settings;
    send(greeting(video.has_value(), config));
    ProbeResult result{peer.fingerprint(), {}, {}};
    auto login = resuming ? nullptr : config.login;
    std::string challenge;
    bool attempted = false, owns_input = false;
    auto authenticate = [&](pb::ControlMessage request) {
        auto method = request.mutable_sign_in();
        if (method->has_paired_device())
            method->mutable_paired_device()->set_signature(
                key.sign_der(identity::Proof::challenge(result.fingerprint, challenge)));
        send(request);
        attempted = true;
        if (login) {
            deadline = Clock::now() + config.timeout;
            if (method->has_attended()) {
                deadline += 60s;
                login->awaiting_approval();
            }
        }
    };
    for (;;) {
        check();
        if (login && !attempted && !challenge.empty()) {
            if (auto request = login->take())
                authenticate(std::move(*request));
        }
        auto due = deadline;
        if (input && result.signed_in) {
            auto requests = input->drain(writer);
            for (uint32_t display = 0; display < max_displays; ++display)
                if (requests.changed_pauses.test(display))
                    video->pause(display, requests.paused.test(display));
            layout.sync_pauses(requests.paused, send);
            if (!streaming && !interrupted && requests.display_count) {
                // All pictures can be intentionally suspended across a resume.
                // Keep the host activity timer independent of frame delivery.
                if (requests.paused.count() == requests.display_count) {
                    if (guard)
                        guard->connected();
                    deadline = Deadline::max();
                } else if (deadline == Deadline::max()) {
                    deadline = Clock::now() + config.timeout;
                    due = std::min(due, deadline);
                }
            }
            if (requests.remove_access) {
                pb::ControlMessage request;
                request.mutable_remove_access();
                send(request);
            }
            if (requests.request_logs) {
                pb::ControlMessage request;
                request.mutable_log_request();
                send(request);
                requested_logs.begin();
            }
            due = std::min(due, requests.deadline);
            if (config.events && requests.stopped.any())
                config.events->stopped(requests.stopped);
            auto request_ownership = [&](bool take) {
                pb::ControlMessage message;
                message.mutable_input_ownership()->set_owns_input(take);
                send(message);
            };
            if (requests.release) {
                owns_input = false;
                if (sharing)
                    sharing->control(false);
                if (microphone)
                    microphone->sync(false, false, *video, send);
                request_ownership(false);
            }
            if (requests.acquire)
                request_ownership(true);
            if (requests.keyframes.any())
                for (uint32_t display = 0; display < max_displays; ++display)
                    if (requests.keyframes.test(display))
                        video->request_keyframe(display);
        }
        if (offered && config.preferences && config.preferences->displays_pending()) {
            request_displays();
            due = std::min(due, deadline);
        }
        if (result.signed_in && config.preferences && config.preferences->pending())
            pending_settings = settings_message().SerializeAsString();
        if (pending_settings &&
            writer.submit("control", *pending_settings, Clock::now()) == Admission::Accepted)
            pending_settings.reset();
        bool transferring = sharing && sharing->poll();
        if (input && result.signed_in) {
            auto now = Clock::now();
            if (now >= video->reception.next_probe(transferring))
                send(video->reception.probe(now));
            due = std::min(due, video->reception.next_probe(transferring));
        }
        if (writer.bulk_waiting()) {
            if (auto now = Clock::now(); now >= next_share) {
                writer.share_path({}, now);
                next_share = now + 100ms;
            }
            due = std::min(due, next_share);
        }
        auto sent = writer.flush(Clock::now());
        if (media_requested) {
            auto media_deadline = video->poll();
            const auto current = video->current();
            if (input)
                input->pictures(current);
            if ((!streaming || interrupted) && current.any()) {
                interrupted = false;
                agent_notice.clear();
                streaming = true;
                starting.reset();
                if (!input)
                    return result;
                input_mode = DirectInput::Mode::Display;
                owns_input = input->ownership(owns_input, input_mode);
                due = Clock::now(); // Drain controller arrivals queued by ownership.
                if (guard)
                    guard->connected();
                deadline = Deadline::max();
            }
            due = std::min(due, media_deadline);
        }
        if (input && result.signed_in) {
            activity.received(last_data->load(std::memory_order_relaxed));
            activity.received(video->last_media);
            auto now = Clock::now();
            if (auto state = activity.change(now); state && config.events)
                config.events->host_update(*state);
            if (activity.lost(now))
                throw Lost("host silent for six seconds");
            due = std::min(due, activity.deadline());
        }
        auto message = control->receive();
        if (!message) {
            if (media_requested && microphone) {
                microphone->sync(owns_input, video->microphone_ready(), *video, send);
                microphone->flush(*video);
            }
            if (input && result.signed_in) {
                bool pointers = receive_pointers(channels, participants, config.events, layout);
                if (auto packet = gamepad->receive()) {
                    auto &bytes = std::get<rtc::binary>(*packet);
                    auto feedback =
                        input->feedback({reinterpret_cast<const char *>(bytes.data()), bytes.size()});
                    if (feedback && config.events)
                        config.events->gamepad_feedback(*feedback);
                    continue;
                }
                if (pointers)
                    continue;
            }
            // An immediate send has no buffered-low edge. Continue
            // draining queued records until blocked or out of work.
            if (!sent)
                wake->wait(due);
            continue;
        }
        auto &bytes = std::get<rtc::binary>(*message);
        pb::ControlMessage reply;
        if (bytes.size() > 256 * 1024 || !reply.ParseFromArray(bytes.data(), static_cast<int>(bytes.size())))
            throw std::runtime_error("invalid host control message");
        const bool display_failure = reply.has_error() &&
                                     (reply.error().code() == pb::ERROR_CODE_ENCODER_FAILED ||
                                      reply.error().code() == pb::ERROR_CODE_DISPLAY_UNAVAILABLE);
        if (reply.has_hello() && !result.welcome) {
            auto &hello = reply.hello();
            if (hello.protocol_major() != protocol_major)
                throw SessionEnded(hello.protocol_major() < protocol_major ? ARC_HOST_OUTDATED
                                                                           : ARC_CLIENT_OUTDATED,
                                   "client and host use different protocol versions");
            if (resume.instance && *resume.instance != hello.instance_id())
                throw SessionEnded(ARC_HOST_RESTARTED, "host restarted during resume");
            resume.instance = hello.instance_id();
            result.welcome = hello;
            if (input)
                input->welcome(hello);
            if (!config.paired && !config.login)
                return result;
            if (!login && !resuming &&
                std::ranges::find(hello.sign_in_methods(), pb::SIGN_IN_METHOD_PAIRED_DEVICE) ==
                    hello.sign_in_methods().end())
                throw std::runtime_error("paired sign-in unavailable");
        } else if (result.welcome && challenge.empty() && reply.has_sign_in_challenge()) {
            challenge = reply.sign_in_challenge().challenge();
            if (challenge.size() != 32)
                throw std::runtime_error("unexpected challenge size");
            if (login) {
                // User interaction has no network setup deadline. Submitted
                // requests and first-frame delivery each get their own bound.
                if (guard)
                    guard->connected();
                deadline = Deadline::max();
                login->begin(result.fingerprint, *result.welcome, wake);
            } else {
                pb::ControlMessage request;
                if (resuming)
                    request.mutable_sign_in()->set_resume_token(resume.token);
                else
                    request.mutable_sign_in()->mutable_paired_device();
                authenticate(std::move(request));
            }
        } else if (attempted && !result.signed_in && reply.has_sign_in_result()) {
            if (!reply.sign_in_result().success()) {
                if (resuming)
                    throw SessionEnded(ARC_CONNECTION_LOST, "session resume refused");
                if (!login)
                    throw std::runtime_error("paired device refused");
                attempted = false;
                deadline = Deadline::max();
                login->failed(reply.sign_in_result());
                continue;
            }
            if (login)
                deadline = Clock::now() + config.timeout;
            signals.signed_in = true;
            if (guard)
                guard->signed_in();
            resume.token = reply.sign_in_result().resume_token();
            resume.until = Deadline::max();
            resume.failures = 0;
            auto &accepted = reply.sign_in_result();
            result.signed_in.emplace(
                SessionAccess{accepted.account_name(),
                              accepted.role(),
                              {accepted.mac_addresses().begin(), accepted.mac_addresses().end()}});

            if (!video)
                return result;
            if (config.sharing)
                sharing.emplace(*config.sharing, writer, channels, config.sharing_sink, wake);
            if (input) {
                input->access(accepted.role());
                activity.received(Clock::now());
            }
            send(settings_message());
        } else if (result.signed_in && reply.has_display_offer()) {
            // An offer replaces the inventory when no layout is running.
            // Retire video subscriptions but keep negotiated tracks and sound.
            if (!layout.host.empty()) {
                video->update({});
                layout = {};
                if (input) {
                    input->displays({});
                    input_mode = DirectInput::Mode::Keyboard;
                    owns_input = input->ownership(owns_input, input_mode);
                }
            }
            requested = streaming = false;
            starting.reset();
            const auto &offer = reply.display_offer();
            bool choose = config.choose_displays &&
                          (!resume.display_selected || offered || offer.monitors().empty());
            offered = true;
            interrupted = false;
            agent_notice.clear();
            if (config.preferences)
                config.preferences->offer(offer);
            if (config.events && (!resume.reported_login || choose)) {
                config.events->display_offer(*result.signed_in, *result.welcome, offer, resume.reported_login);
                resume.reported_login = true;
            }
            if (choose || (input && offer.monitors().empty())) {
                if (guard)
                    guard->connected();
                deadline = Deadline::max();
            } else {
                const auto &modes = offer.modes();
                if (!config.preferences &&
                    std::ranges::find(modes, pb::DISPLAY_MODE_HOST_DISPLAYS) == modes.end())
                    throw std::runtime_error("host display mode unavailable");
                request_displays();
            }
        } else if (requested && reply.has_display_status()) {
            auto &status = *reply.mutable_display_status();
            if ((status.mode() != pb::DISPLAY_MODE_HOST_DISPLAYS &&
                 status.mode() != pb::DISPLAY_MODE_VIRTUAL_DISPLAYS_ONLY) ||
                status.displays_size() < 1 || status.displays_size() > (input ? max_displays : 1))
                throw std::runtime_error("unexpected host display layout");
            // Bind feedback to the host numbers before mapping the layout to
            // the decoder slots used by the window.
            video->update(status);
            layout.assign(status);
            if (!streaming) {
                starting.reset();
                for (auto id : layout.host)
                    starting.set(id);
            }
            if (input) {
                input->displays(layout.host);
                input->pictures(video->current());
            }
            if (config.preferences)
                config.preferences->layout(status);
            if (config.events)
                config.events->streaming(status);
        } else if (result.signed_in && reply.has_video_start()) {
            video->start(reply.video_start());
        } else if (result.signed_in && reply.has_input_ownership()) {
            owns_input = reply.input_ownership().owns_input();
            if (input)
                owns_input = input->ownership(owns_input, input_mode);
            if (sharing)
                sharing->control(owns_input && (result.signed_in->role == pb::ROLE_CONTROLLER ||
                                                result.signed_in->role == pb::ROLE_OWNER));
            if (owns_input)
                writer.discard_presence();
            else {
                writer.discard_input();
                if (microphone)
                    microphone->sync(false, false, *video, send);
            }
            if (config.events)
                config.events->input_ownership(owns_input);
        } else if (result.signed_in && reply.has_clock_reply()) {
            auto now = Clock::now();
            const auto &clock = reply.clock_reply();
            if (auto sent = video->reception.reply(clock, now)) {
                writer.received(clock.host_send_us(), now);
                writer.arrived(*sent, clock.host_receive_us());
            }
        } else if (result.signed_in && reply.has_statistics()) {
            if (config.events && layout.local(*reply.mutable_statistics())) {
                auto report = video->reception.report(std::move(*reply.mutable_statistics()), Clock::now());
                report.route = selected_route(connection);
                config.events->host_update(std::move(report));
            }
        } else if (result.signed_in && reply.has_participants()) {
            participants.replace(reply.participants());
            if (input)
                input->participants(participants.shared());
            if (!participants.shared())
                writer.discard_presence();
            if (config.events)
                config.events->host_update(std::move(*reply.mutable_participants()));
        } else if (result.signed_in && reply.has_host_log()) {
            if (config.events && result.signed_in->role == pb::ROLE_OWNER &&
                requested_logs.accept(reply.host_log()))
                config.events->host_update(std::move(*reply.mutable_host_log()));
        } else if (result.signed_in && reply.has_session_end_warning()) {
            auto reason = reply.session_end_warning().reason();
            if (config.events && (reason == pb::SESSION_END_REASON_IDLE_TIMEOUT ||
                                  reason == pb::SESSION_END_REASON_TIME_LIMIT))
                config.events->host_update(reply.session_end_warning());
        } else if (result.signed_in && reply.has_console_sign_in_result()) {
            if (config.events && result.welcome->console_sign_in())
                config.events->host_update(std::move(*reply.mutable_console_sign_in_result()));
        } else if (result.signed_in && reply.has_gamepad_status()) {
            if (input && input->status(reply.gamepad_status()) && config.events)
                config.events->gamepad_status(reply.gamepad_status());
        } else if (result.signed_in && reply.has_lock_keys()) {
            if (config.events)
                config.events->lock_keys(reply.lock_keys());
        } else if (result.signed_in && reply.has_capture_hint()) {
            if (config.events)
                config.events->capture_hint(reply.capture_hint());
        } else if (result.signed_in && reply.has_audio_endpoints()) {
            if (config.events)
                config.events->audio_endpoints(reply.audio_endpoints());
        } else if (result.signed_in && reply.has_audio_format()) {
            auto &format = reply.audio_format();
            auto &mapping = format.mapping();
            media->set_format({format.channels(),
                               format.streams(),
                               format.coupled_streams(),
                               {mapping.begin(), mapping.end()}});
        } else if (reply.has_error() && reply.error().code() == pb::ERROR_CODE_VERSION_MISMATCH) {
            throw SessionEnded(reply.error().update_side() == "client" ? ARC_CLIENT_OUTDATED
                                                                       : ARC_HOST_OUTDATED,
                               reply.error().message());
        } else if (result.signed_in && microphone && reply.has_error() &&
                   reply.error().code() == pb::ERROR_CODE_DEVICE_UNAVAILABLE) {
            config.preferences->microphone(false);
            microphone->sync(owns_input, false, *video, send);
            if (config.events)
                config.events->microphone_unavailable(reply.error().message());
        } else if (result.signed_in && input && reply.has_error() &&
                   (reply.error().code() == pb::ERROR_CODE_AGENT_UNAVAILABLE ||
                    (!requested && display_failure))) {
            // The service stays connected and still answers clock probes. A
            // console change can outlast setup, but not the host silence rule.
            if (guard)
                guard->connected();
            deadline = Deadline::max();
            if (reply.error().code() == pb::ERROR_CODE_AGENT_UNAVAILABLE) {
                if (!interrupted || input_mode != DirectInput::Mode::Waiting) {
                    interrupted = true;
                    input_mode = DirectInput::Mode::Waiting;
                    writer.discard_input();
                    input->agent_stopped();
                    video->agent_stopped();
                }
            } else if (interrupted) {
                input_mode = DirectInput::Mode::Keyboard;
                owns_input = input->ownership(owns_input, input_mode);
            }
            if (config.events && agent_notice != reply.error().message()) {
                agent_notice = reply.error().message();
                config.events->host_update(std::move(*reply.mutable_error()));
            }
        } else if (requested && reply.has_error() && (display_failure || !reply.error().displays().empty())) {
            const auto &error = reply.error();
            for (auto id : error.displays()) {
                if (id >= max_displays)
                    throw std::runtime_error("invalid failed display number");
                starting.reset(id);
            }
            if (!streaming && (error.displays().empty() || starting.none()))
                throw std::runtime_error(error.message());
            if (input && interrupted && display_failure) {
                // A replacement agent can accept keys to wake a monitor.
                // Keep coordinates disabled until a fresh picture arrives.
                input_mode = DirectInput::Mode::Keyboard;
                owns_input = input->ownership(owns_input, input_mode);
            }
            if (config.events)
                config.events->host_update(std::move(*reply.mutable_error()));
        } else if (reply.has_error() && result.signed_in && input && config.events && streaming) {
            config.events->host_update(std::move(*reply.mutable_error()));
        } else if (reply.has_error())
            throw std::runtime_error(reply.error().message());
        else if (result.signed_in && reply.has_microphone())
            continue;
        else
            throw std::runtime_error("unexpected probe response");
    }
}

template <class Link>
ProbeResult run_session(Link &link, const ice::Options &settings, const SessionConfig &config, Media *media,
                        std::stop_token stop, DirectInput *input, Resume &resume, DeadlineGuard *guard,
                        Deadline deadline, const std::shared_ptr<SessionWake> &wake) {
    auto rtc_config = settings.configuration();
    rtc_config.pacedWritable = [wake] { wake->signal_writable(); };
    rtc::PeerConnection connection(rtc_config);
    connection.onGatheringStateChange([wake](auto) { wake->notify(); });
    connection.onStateChange([wake](auto) { wake->notify(); });
    std::optional<MediaTracks> video;
    if (media)
        video.emplace(*media, connection, wake);
    Signals signals;
    auto channels = open_channels(connection);
    auto finish = [&](std::string_view reason) {
        if (signals.task.valid()) {
            bool stopped = stop.stop_requested();
            signals.finish(link, guard, stopped ? "ended" : reason, stopped && !signals.signed_in);
        }
    };
    ProbeResult result;
    try {
        result = exchange(link, connection, channels, video, signals, config, media, stop, input, resume,
                          guard, deadline, wake);
    } catch (const Lost &) {
        finish("connection_lost");
        throw;
    } catch (const boost::system::system_error &error) {
        finish(lost_connection(error.code()) ? "connection_lost" : "error");
        throw;
    } catch (...) {
        finish("error");
        throw;
    }
    finish("ended");
    return result;
}

// Keep the deadline and cancellation active across CONNECT, TLS, broker
// authentication, directory lookup and the first usable session response.
struct BrokerDial {
    const BrokerRoute &route;
    Deadline deadline;
    std::stop_token stop;
    std::optional<DeadlineGuard> guard;
    std::optional<std::stop_callback<std::function<void()>>> cancel;
    BrokerDial(const BrokerRoute &route, Deadline deadline, std::stop_token stop)
        : route(route), deadline(deadline), stop(stop) {}
    Tcp::socket operator()(boost::asio::io_context &loop, const broker::Address &address) {
        std::optional<rtc::ProxyServer> proxy;
        if (route.proxy)
            proxy = http_proxy(*route.proxy);
        std::stop_callback stop_dial(stop, [&] { loop.stop(); });
        auto tcp =
            dial(loop, proxy ? proxy->hostname : address.host, proxy ? proxy->port : address.port, deadline);
        guard.emplace(tcp.native_handle(), deadline);
        cancel.emplace(stop, [this] { guard->interrupt(); });
        if (proxy)
            broker::open_tunnel(tcp, proxy_request(address.host, address.port, *proxy), stop);
        return tcp;
    }
};

ProbeResult connect_session(const SessionConfig &config, Media *media, std::stop_token stop,
                            DirectInput *input, Resume &resume) {
    if (media && !config.paired && !config.login)
        throw std::invalid_argument("video requires sign-in");
    auto deadline = std::min(Clock::now() + config.timeout, resume.until);
    auto wake = std::make_shared<SessionWake>();
    struct InputLifetime {
        DirectInput *input;
        SessionEvents *events;
        ~InputLifetime() {
            if (input) {
                auto stopped = input->detach();
                if (events && stopped.any())
                    events->stopped(stopped);
            }
        }
    } lifetime{input, config.events};
    if (input)
        input->attach(wake);
    if (config.preferences)
        config.preferences->attach(wake);
    std::stop_callback notify(stop, [&] { wake->notify(); });
    if (config.account) {
        resume.key = config.account->device_profile().key;
        auto session =
            config.account->open(config.host, config.pin, config.bind, deadline, stop, !resume.token.empty());
        return run_session(session, session.options(), config, media, stop, input, resume, nullptr, deadline,
                           wake);
    }
    boost::asio::io_context loop;
    auto tcp = [&] {
        std::stop_callback stop_dial(stop, [&] { loop.stop(); });
        return dial(loop, config.host, config.port, deadline);
    }();
    DeadlineGuard guard(tcp.native_handle(), deadline);
    guard.cancel_on(stop);
    auto authority = config.host.find(':') == std::string::npos ? config.host : "[" + config.host + "]";
    authority += ":" + std::to_string(config.port);
    auto local = tcp.local_endpoint().address();
    try {
        auto link = direct::Socket::connect(std::move(tcp), authority, config.pin,
                                            [](auto key) -> bool { throw Unconfirmed{key}; });
        if (!resume.key)
            resume.key = identity::Device::load_or_create(config.key);
        ice::Options settings{ice::Policy::DirectOnly, ice::ephemeral, {}, {}};
        if (local.is_loopback())
            settings.bind = local.to_string();
        return run_session(link, settings, config, media, stop, input, resume, &guard, deadline, wake);
    } catch (const Unconfirmed &first) {
        return {first.pin, std::nullopt, std::nullopt};
    }
}
} // namespace

void visit_link(const BrokerRoute &route, const broker::Profile &profile, std::stop_token stop,
                const std::function<broker::Json(const broker::Json &)> &resume,
                const std::function<void(broker::Link &, broker::Json)> &connected) {
    BrokerDial connect(route, Clock::now() + std::chrono::seconds(10), stop);
    broker::Link link(route.address, profile, std::ref(connect));
    link.send(resume(link.registration()));
    auto directory = link.receive();
    if (directory.at("type") != "hosts")
        throw std::invalid_argument("expected broker host list");
    connect.guard->connected();
    connected(link, std::move(directory));
}

AccountInfo enroll_device(const SessionConfig &config, const ApprovalPrompt &prompt, std::stop_token stop) {
    const auto &route = config.broker.value();
    auto profile = client_profile(identity::Device::load_or_create(config.key), config.device_name);
    auto ticket = [&] {
        BrokerDial dialer(route, Clock::now() + config.timeout, stop);
        return broker::authorize(route.address, profile, std::ref(dialer));
    }();
    auto code = ticket.at("user_code").get<std::string>();
    auto device_code = ticket.at("device_code").get<std::string>();
    auto interval = std::chrono::seconds(ticket.at("interval").get<uint32_t>());
    auto duration = std::chrono::seconds(ticket.at("expires_in").get<uint32_t>());
    if (interval < 1s || duration < interval || duration > 1h || code.size() != 9 ||
        broker::normalize(code) != code)
        throw std::invalid_argument("invalid broker approval challenge");
    auto until = Clock::now() + duration;
    prompt(route.address.origin, code, duration);
    std::mutex mutex;
    std::unique_lock lock(mutex);
    std::condition_variable_any changed;
    while (!stop.stop_requested()) {
        changed.wait_until(lock, stop, std::min(until, Clock::now() + interval), [] { return false; });
        if (stop.stop_requested())
            break;
        if (Clock::now() >= until)
            throw std::runtime_error("broker authorization expired");
        try {
            BrokerDial dialer(route, std::min(until, Clock::now() + config.timeout), stop);
            auto record = broker::poll(route.address, profile, device_code, std::ref(dialer));
            auto &account = record.at("account");
            AccountInfo info{record.at("device_id"), account.at("email"), account.at("display_name")};
            if (info.device_id.empty())
                throw std::invalid_argument("empty broker device ID");
            return info;
        } catch (const broker::Refused &error) {
            std::string_view reason = error.what();
            if (reason == "slow_down")
                interval += 5s;
            else if (reason != "authorization_pending")
                throw;
        }
    }
    throw std::runtime_error("broker enrollment cancelled");
}
ProbeResult probe(const SessionConfig &config, Media *video) {
    Resume resume;
    if (!config.broker)
        return connect_session(config, video, {}, nullptr, resume);
    auto profile = client_profile(identity::Device::load_or_create(config.key), config.device_name);
    BrokerAccount account(std::move(profile), *config.broker, nullptr);
    auto request = config;
    request.account = &account;
    return connect_session(request, video, {}, nullptr, resume);
}

void stream(const SessionConfig &settings, Media &media, DirectInput &input, std::stop_token stop) {
    auto config = settings;
    if (!config.pin && (!config.login || config.account || config.broker))
        throw std::invalid_argument("streaming requires a confirmed host fingerprint");
    Resume resume;
    while (!stop.stop_requested()) {
        std::string reason;
        try {
            if (!config.pin) {
                // Probe TLS alone. The approval can outlive the host's upgrade
                // timeout. Redial and check the pin again before sending data.
                auto first = connect_session(config, nullptr, stop, nullptr, resume);
                if (stop.stop_requested() || !config.login->compare(first.fingerprint, stop))
                    return;
                config.pin = first.fingerprint;
            }
            connect_session(config, &media, stop, &input, resume);
            return;
        } catch (const direct::ChangedKey &error) {
            throw SessionEnded(ChangedHost{config.pin.value(), error.observed});
        } catch (const boost::system::system_error &error) {
            if (stop.stop_requested())
                return;
            if (error.code() == boost::asio::error::host_not_found ||
                error.code() == boost::asio::error::host_not_found_try_again)
                throw SessionEnded(ARC_HOST_UNREACHABLE, error.what());
            if (!lost_connection(error.code()))
                throw;
            reason = error.what();
        } catch (const Lost &error) {
            if (stop.stop_requested())
                return;
            reason = error.what();
        } catch (const std::exception &) {
            if (stop.stop_requested())
                return;
            throw;
        }
        media.interrupted();
        if (!resume.retry(stop)) {
            if (stop.stop_requested())
                return;
            throw SessionEnded(resume.token.empty() ? ARC_HOST_UNREACHABLE : ARC_CONNECTION_LOST, reason);
        }
        if (config.events)
            config.events->reconnecting(resume.failures + 1, reason);
    }
}
} // namespace arc::client
