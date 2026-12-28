// SPDX-License-Identifier: MPL-2.0
#include "control_secrets.hpp"
#include "log.hpp"
#include "worker.hpp"
#include "protocol.hpp"
#include "proxy_address.hpp"
#include "audio_rate.hpp"
#include <algorithm>
#include <limits>
#include <set>
#include <system_error>
namespace arc::host {
namespace {
void require(bool test) {
    if (!test)
        throw std::invalid_argument("invalid worker request");
}
identity::Proof dtls(identity::Role role, std::string_view fingerprint) {
    identity::validate_dtls_fingerprint(fingerprint);
    return identity::Proof::description(role, "a=fingerprint:" + std::string(fingerprint));
}
// The network process and the client both need to know which start a layout
// describes.
void append(ipc::Controls &out, pb::ControlMessage &message, uint64_t stream) {
    if (message.has_display_status())
        message.mutable_display_status()->set_stream_id(stream);
    out.add_messages(message.SerializeAsString());
}
} // namespace
Worker::Connection::Connection(identity::PublicKey client, Access &access, const pb::Hello &policy,
                               Fingerprint host, std::optional<std::string> address, std::vector<std::string> macs,
                               bool brokered)
    : peer(std::move(client)), session(access, policy, std::move(macs), host, peer, std::move(address), brokered) {
}
struct Worker::BrokerAttempt {
    ConnectionId id;
    broker::Address address;
    bool answered = false;
    std::optional<Time> connected;
};
void Worker::set_broker(std::shared_ptr<BrokerState> state, std::string host_name) {
    stop_broker();
    // A settings change withdraws all sessions admitted under that account,
    // including sessions whose signaling link has since disconnected.
    access.forget_broker_grants();
    bool retired = false;
    for (auto it = connections.begin(); it != connections.end();) {
        auto &[id, connection] = *it++;
        if (connection.session.brokered()) {
            if (prompt && prompt->connection == id)
                close_prompt();
            retire(id, ipc::BROKER_ACCOUNT_CHANGED);
            retired = true;
        }
    }
    if (retired)
        participants();
    start_broker(std::move(state), std::move(host_name));
}
void Worker::stop_broker() {
    broker_retry = Time::max();
    if (broker_attempt)
        notice(broker_attempt->id).mutable_closed();
    broker_attempt.reset();
    broker_state.reset();
}
void Worker::start_broker(std::shared_ptr<BrokerState> state, std::string host_name) {
    broker_state = std::move(state);
    broker_configuration = 0;
    broker_host = std::move(host_name);
    last_broker_failure.clear();
    broker_delay = std::chrono::seconds(1);
    // A worker restart retries a lost dial, but must not reactivate an
    // unknown device. Only a new configuration replaces that stopped state.
    if (broker_state->status().phase != BrokerStatus::Stopped)
        dial_broker();
}
void Worker::broker_lost(Time now, ipc::BrokerEvent::Kind cause) {
    using namespace std::chrono_literals;
    if (broker_attempt->connected && now - *broker_attempt->connected >= 60s)
        broker_delay = 1s;
    std::string reason;
    switch (cause) {
    case ipc::BrokerEvent::CONNECTION: reason = "Name resolution or connection failed."; break;
    case ipc::BrokerEvent::PROXY: reason = "Proxy discovery or connection failed."; break;
    case ipc::BrokerEvent::CERTIFICATE: reason = "The broker certificate is not trusted."; break;
    case ipc::BrokerEvent::TIMEOUT: reason = "The broker timed out."; break;
    default: reason = "Broker protocol error."; break;
    }
    if (last_broker_failure != reason)
        log::write(log::Level::Warning, "Broker link lost origin=" + broker_attempt->address.origin + " " + reason);
    last_broker_failure = reason;
    broker_attempt.reset();
    broker_retry = now + broker_delay;
    broker_state->publish({BrokerStatus::Waiting, broker_retry, std::move(reason)});
    broker_delay = std::min(broker_delay * 2, 60s);
}
void Worker::dial_broker() {
    broker_retry = Time::max();
    // Reject oversized settings before building a service IPC frame. A
    // malformed endpoint must not take the direct worker down with it.
    if (broker_state->url.size() > 65536 || broker_state->proxy.size() > 65536) {
        broker_state->publish({BrokerStatus::Stopped, Time::max(), "Broker or proxy address is too long."});
        return;
    }
    broker::Address address;
    try {
        address = broker::Address::parse(broker_state->url);
    } catch (const std::invalid_argument &) {
        broker_state->publish({BrokerStatus::Stopped, Time::max(), "Invalid broker address."});
        log::write(log::Level::Warning, "invalid broker address");
        return;
    }
    try {
        if (!broker_state->proxy.empty())
            address::proxy(broker_state->proxy);
    } catch (const std::invalid_argument &) {
        broker_state->publish({BrokerStatus::Stopped, Time::max(), "Invalid proxy address."});
        log::write(log::Level::Warning, "Invalid broker proxy setting origin=" + address.origin);
        return;
    }
    auto url = address.origin;
    if (address.pin)
        url += "#sha256=" + address.pin->hex();
    auto id = allocate();
    broker_state->publish({BrokerStatus::Connecting});
    broker_attempt = std::make_unique<BrokerAttempt>(BrokerAttempt{id, std::move(address)});
    auto open = notice(id).mutable_broker_open();
    open->set_url(std::move(url));
    open->set_proxy_url(broker_state->proxy);
    open->set_mode(broker_state->mode);
    open->set_port_mapping(broker_state->port_mapping);
    if (!broker_configuration)
        broker_configuration = id;
    open->set_configuration(broker_configuration);
}
ipc::BrokerPresence Worker::broker_presence() const {
    ipc::BrokerPresence presence;
    for (auto &[id, connection] : connections) {
        auto &session = connection.session;
        if (session.stage() != Stage::Active)
            continue;
        presence.set_count(presence.count() + 1);
        if (broker_state->names)
            presence.add_users(session.participant(uint32_t(id)).name());
    }
    return presence;
}
void Worker::publish_presence() {
    if (broker_attempt && broker_attempt->connected)
        *notice(broker_attempt->id).mutable_broker_presence() = broker_presence();
}
Worker::Worker(uint64_t id, const identity::Device &key, Access &store, ServiceEvents &owner)
    : signer(key), access(store), events(owner), generation(id) {
    require(generation != 0);
}
Worker::~Worker() {
    stop();
}
bool Worker::enable_gamepads(const pb::Hello &policy) {
    if (!policy.gamepad_input() || !motor_wake)
        return false;
    if (!gamepads) {
        gamepads = events.gamepad_factory;
#ifdef _WIN32
        if (!gamepads)
            gamepads = windows_gamepads();
#endif
    }
    return bool(gamepads);
}
void Worker::admit(const ipc::BrokerAdmit &offer, const pb::Hello &policy, ipc::Reply &reply) {
    // Network input can reject one invitation, never the worker generation.
    auto &id = offer.session_id();
    if (id.empty() || id.size() > 256 || offer.account_name().size() > 512 ||
        offer.protocol_major() != protocol_major || offer.client_key().size() > 128 ||
        offer.hello_key() != offer.client_key() || offer.signature().size() > 128 ||
        offer.fingerprint().size() > 128 || connections.size() >= 64 ||
        std::ranges::any_of(id, [](unsigned char c) { return c < 32 || c == 127; }) ||
        std::ranges::any_of(connections, [&](auto &entry) { return entry.second.broker_session_id == id; }))
        return;
    std::optional<identity::PublicKey> peer;
    try {
        peer = identity::PublicKey::parse(offer.client_key());
        if (!peer->verify(dtls(identity::Role::Client, offer.fingerprint()), offer.signature()))
            return;
    } catch (const std::exception &) {
        return;
    }
    auto connection = open(std::move(*peer), policy, {}, BrokerSession{broker_attempt->id, id, offer.account_name()});
    connections.at(connection).admitted_fingerprint = offer.fingerprint();
    auto accepted = reply.mutable_broker_accepted();
    accepted->set_connection(connection);
    accepted->set_negotiation(permit_answer(connection));
}
ConnectionId Worker::open(identity::PublicKey peer, const pb::Hello &policy,
                          std::optional<std::string> address, std::optional<BrokerSession> broker_link) {
    if (broker_link)
        require(broker_attempt && broker_attempt->connected && broker_attempt->id == broker_link->link &&
                !broker_link->id.empty() && broker_link->id.size() <= 256);
    auto id = allocate();
    auto greeting = policy;
    greeting.set_gamepad_input(enable_gamepads(policy));
    if (events.audit)
        events.audit->begin(id, peer.fingerprint(), broker_link ? "broker session " + broker_link->id
                                                                  : address.value_or("local"));
    connections.try_emplace(id, std::move(peer), access, greeting, signer.public_key().fingerprint(),
                            std::move(address), events.wake_addresses ? events.wake_addresses() : std::vector<std::string>{},
                            broker_link.has_value());
    if (broker_link) {
        auto &connection = connections.at(id);
        connection.broker_session_id = std::move(broker_link->id);
        connection.broker_account = std::move(broker_link->account_name);
    }
    return id;
}
ConnectionId Worker::allocate() {
    require(running() && last_connection < std::numeric_limits<uint32_t>::max());
    return ++last_connection;
}
ConnectionId Worker::attach(std::shared_ptr<DirectEndpoint> endpoint, pb::Hello policy, std::string address) {
    auto id = allocate();
    policy.set_gamepad_input(enable_gamepads(policy));
    direct.emplace(id, Direct{std::move(endpoint), std::move(policy), std::move(address)});
    return id;
}
void Worker::shutdown_clients() {
    stop_broker();
    close_prompt();
    for (auto it = connections.begin(); it != connections.end();) {
        auto &[id, connection] = *it++;
        if (connection.session.stage() == Stage::Active)
            retire(id, ipc::HOST_SHUTDOWN);
    }
}
bool Worker::departing() const {
    return std::ranges::any_of(direct, [](const auto &entry) {
        return entry.second.departure != ipc::NO_DEPARTURE;
    });
}
void Worker::disconnect(ConnectionId id, Time now, bool lost, std::string_view refused) {
    if (broker_attempt && broker_attempt->id == id) {
        broker_lost(now);
        return;
    }
    auto entry = connections.find(id);
    bool signed_in = entry != connections.end() && entry->second.session.stage() == Stage::Active;
    if (prompt && prompt->connection == id)
        close_prompt();
    if (entry != connections.end()) {
        if (entry->second.session.controls())
            events.action(id, InputReleased{});
        entry->second.session.finish(now);
        connections.erase(entry);
        if (events.audit)
            events.audit->end(id, !refused.empty() ? refused
                                  : lost           ? "Connection lost"
                                                   : "Client disconnected");
        events.ending(id, lost, now);
        publish_layouts();
    }
    if (auto socket = direct.extract(id); !socket.empty())
        socket.mapped().endpoint->cancel();
    if (signed_in) {
        refresh_clipboard();
        refresh_sound();
        participants();
    }
}

// Expiry or replacement revokes all authority, including the resume grant,
// before notifying the worker. Only the bounded final signaling write remains.
void Worker::retire(ConnectionId id, ipc::Departure reason) {
    const bool brokered = connections.at(id).session.brokered();
    if (connections.at(id).session.controls())
        events.action(id, InputReleased{});
    connections.erase(id);
    refresh_clipboard();
    refresh_sound();
    if (events.audit)
        events.audit->end(id, ipc::Departure_Name(reason));
    events.ending(id, reason == ipc::REPLACED, Clock::now());
    publish_layouts();
    if (auto link = direct.find(id); link != direct.end()) {
        link->second.departure = reason;
        link->second.remaining = 512;
        auto &end = notice(id);
        end.mutable_header()->set_request(link->second.endpoint->ending());
        end.set_departure(reason);
    } else if (brokered) {
        notice(id).set_departure(reason);
    } else {
        notice(id).mutable_closed();
    }
}
uint64_t Worker::Connection::begin(Pending next) {
    require(pending == Pending::None && session.stage() != Stage::Ended &&
            negotiation != std::numeric_limits<uint64_t>::max());
    pending = next;
    return ++negotiation;
}
uint64_t Worker::permit_answer(ConnectionId id) {
    return connections.at(id).begin(Connection::Pending::Answer);
}
void Worker::select_displays(ConnectionId id, std::span<const uint8_t> permitted) {
    auto &connection = connections.at(id);
    connection.displays.reset();
    for (auto display : permitted)
        connection.displays.set(display);
}
bool Worker::reserve_media(ConnectionId id, size_t bytes, bool audio_only) {
    auto &connection = connections.at(id);
    if (connection.session.stage() != Stage::Active ||
        (connection.pending != Connection::Pending::None && !(audio_only && connection.audio_confirmed)) ||
        bytes > media_window - connection.outstanding)
        return false;
    connection.outstanding += bytes;
    return true;
}
void Worker::media_ready(ConnectionId id, uint64_t request) {
    auto entry = connections.find(id);
    if (entry == connections.end() || entry->second.waiting_for_media != request)
        return;
    auto &connection = entry->second;
    connection.waiting_for_media = 0;
    if (connection.session.stage() == Stage::Active &&
        (connection.pending == Connection::Pending::None || connection.audio_confirmed))
        notice(id).mutable_media_ready();
}
void Worker::read_media(ConnectionId id, Connection &connection, ipc::Reply &reply, bool audio_only) {
    auto &chunk = *reply.mutable_media();
    using arc::ipc::Kind;
    require(connection.session.stage() == Stage::Active && connection.feed.has_value());
    auto &feed = *connection.feed;
    if (audio_only) {
        if (!connection.audio_confirmed || !feed.take_audio || !connection.sound)
            return;
        require(!connection.sending || connection.sending->kind != Kind::Video);
    } else {
        require(connection.pending == Connection::Pending::None);
    }
    while (!connection.sending) {
        require(!connection.outstanding);
        connection.waiting_for_media = 0;
        MediaWake wake;
        if (media_wake)
            wake = [notify = media_wake, id, request = last_request] { notify(id, request); };
        auto result = (audio_only ? feed.take_audio : feed.take)(std::move(wake));
        if (auto end = std::get_if<MediaEnd>(&result)) {
            reply.set_media_failure(*end == MediaEnd::Overrun ? ipc::MEDIA_OVERRUN : ipc::AGENT_STOPPED);
            return;
        }
        auto frame = std::get<FrameRef>(std::move(result));
        if (!frame) {
            connection.waiting_for_media = last_request;
            return;
        }
        require(!frame->data.empty());
        if (frame->kind == Kind::Video) {
            require(feed.video.test(frame->display));
            // Records of an earlier stream can still wait in this queue or
            // in the ring after the viewer has moved to another one.
            if (frame->stream_id != connection.stream_id || !connection.live_video.test(frame->display))
                continue;
        } else if (!connection.accepts(*frame))
            continue;
        require(!audio_only || frame->kind != Kind::Video);
        require(reserve_media(id, frame->data.size(), audio_only));
        chunk.set_kind(static_cast<uint32_t>(frame->kind));
        chunk.set_display(frame->display);
        chunk.set_codec(frame->codec);
        chunk.set_keyframe(frame->keyframe);
        chunk.set_capture_us(frame->capture_us);
        chunk.set_encode_start_us(frame->encode_start_us);
        chunk.set_encode_end_us(frame->encode_end_us);
        chunk.set_stream_id(frame->stream_id);
        connection.sending = std::move(frame);
    }
    const auto &data = connection.sending->data;
    auto count = std::min(data.size() - connection.offset, arc::ipc::media_chunk_limit);
    chunk.set_total(static_cast<uint32_t>(data.size()));
    chunk.set_offset(static_cast<uint32_t>(connection.offset));
    chunk.set_payload(data.data() + connection.offset, count);
    connection.offset += count;
    if (connection.offset == data.size()) {
        connection.offset = 0;
        connection.sending.reset();
    }
}
Time Worker::feedback(Time now, const std::function<void(ConnectionId, const pb::GamepadMessage &)> &send) {
    auto next = Time::max();
    for (auto &[id, connection] : connections)
        if (connection.session.controls())
            next = std::min(next, connection.pads.poll(now, [&](const auto &message) { send(id, message); }));
    return next;
}
void Worker::Connection::stop_microphone() noexcept {
    if (auto cable = std::exchange(microphone, {})) {
        pb::AgentCommand command;
        command.set_stop_microphone(true);
        cable->agent->enqueue(std::move(command));
    }
}
void Worker::Connection::release_input() {
    stop_microphone();
    pads.clear();
}
static void unavailable(ipc::Controls &reply, const char *reason) {
    pb::ControlMessage message;
    message.mutable_error()->set_code(pb::ERROR_CODE_DEVICE_UNAVAILABLE);
    message.mutable_error()->set_message(reason);
    reply.add_messages(message.SerializeAsString());
}
AudioReport::AudioReport(pb::AudioEndpoints endpoints) {
    endpoints.DiscardUnknownFields();
    auto valid = [](const std::string &text) { return text.find('\0') == std::string::npos; };
    if (endpoints.has_microphone_cable()) {
        auto &cable = endpoints.microphone_cable();
        render_id = cable.render_id();
        if (render_id.empty() || !valid(render_id) || !valid(cable.render_name()) || !valid(cable.capture_name()))
            throw std::invalid_argument("invalid microphone cable");
    }
    std::set<std::string_view> ids;
    bool seen_default = false;
    for (auto &output : endpoints.endpoints()) {
        if (output.id().empty() || output.id() == render_id || !valid(output.id()) || !valid(output.name()) ||
            !ids.insert(output.id()).second || (output.is_default() && std::exchange(seen_default, true)))
            throw std::invalid_argument("invalid host audio endpoint");
    }
    pb::ControlMessage control;
    *control.mutable_audio_endpoints() = std::move(endpoints);
    if (control.ByteSizeLong() > max_channel_message)
        throw std::length_error("host audio endpoints exceed control channel limit");
    message = control.SerializeAsString();
}
bool ConsoleEvents::dispatch(pb::AgentEvent &event) {
    if (!event.has_audio_endpoints())
        return false;
    update(AudioReport(std::move(*event.mutable_audio_endpoints())));
    return true;
}
void Worker::Connection::subscribe() {
    if (feed && feed->audio) {
        feed->listen(sound.has_value());
        if (!sound)
            compatible_audio = false;
    }
}
bool Worker::Connection::accepts(const arc::ipc::Frame &frame) {
    using arc::ipc::Kind;
    require(feed->audio && sound && (frame.kind == Kind::Audio || frame.kind == Kind::AudioFormat));
    if (frame.kind == Kind::Audio)
        return compatible_audio;
    // A joining stereo listener can see the previous surround layout until
    // the console drains the old capture and publishes its replacement.
    pb::AudioFormat layout;
    require(frame.data.size() <= max_channel_message &&
            layout.ParseFromArray(frame.data.data(), int(frame.data.size())));
    require(layout.channels() == 2 || layout.channels() == 6 || layout.channels() == 8);
    compatible_audio = layout.channels() <= sound->channels;
    return compatible_audio && session.audio_channels() != 0;
}
void Worker::stop_sound() noexcept {
    if (!capture)
        return;
    pb::AgentCommand command;
    command.set_stop_audio(true);
    console->enqueue(std::move(command));
    capture.reset();
    events.sound_rate(0);
}
void Worker::refresh_clipboard() {
    refresh_files();
    ConnectionId owner = 0;
    if (console && (events.clipboard.to_client() || events.clipboard.from_client()))
        for (auto &[id, connection] : connections)
            if (connection.session.controls()) {
                owner = id;
                break;
            }
    if (owner == clipboard_owner)
        return;
    if (connections.contains(clipboard_owner))
        notice(clipboard_owner).set_clipboard("");
    clipboard_owner = owner;
    if (!console) {
        clipboard_barriers = 0;
        return;
    }
    pb::AgentCommand command;
    *command.mutable_clipboard_settings() = owner ? events.clipboard : pb::ClipboardSettings{};
    // On handoff the agent drops its old window state and acknowledges in
    // order. Ignore late events until every settings change was applied.
    if (console->enqueue(std::move(command)))
        ++clipboard_barriers;
    else
        clipboard_owner = 0;
}

bool Worker::clipboard_allowed(pb::ClipboardMessage &message) const {
    auto supported = [&](const std::string &name) {
        if (name == "application/x-desktoparc-file-list")
            return file_owner && (message.has_request() ? events.files.may_send() : events.files.allowed());
        return name == "text/plain" || name == "text/html" || name == "text/rtf" || name == "image/png";
    };
    if (message.has_cancel())
        return true;
    if (message.has_request())
        return events.clipboard.to_client() && message.request().mimes_size() <= 8 &&
               std::ranges::all_of(message.request().mimes(), supported);
    if (!events.clipboard.from_client())
        return false;
    if (message.has_chunk())
        return supported(message.chunk().mime()) && message.chunk().data().size() <= 65536;
    if (!message.has_offer() || message.offer().formats_size() > 8 ||
        (message.offer().sensitive() && !events.clipboard.sync_sensitive()))
        return false;
    auto formats = message.mutable_offer()->mutable_formats();
    for (int i = formats->size(); i-- > 0;)
        if (!supported(formats->Get(i).mime()))
            formats->DeleteSubrange(i, 1);
    return !formats->empty();
}
void Worker::refresh_sound() {
    if (!console)
        return;
    std::optional<Sound> wanted;
    // Connection IDs preserve arrival order. The first listener selects
    // the device and quality, and everyone must be able to play the mix.
    for (auto &[id, connection] : connections) {
        if (connection.session.stage() != Stage::Active || !connection.sound)
            continue;
        if (!wanted)
            wanted = connection.sound;
        else
            wanted->channels = std::min(wanted->channels, connection.sound->channels);
    }
    if (wanted == capture)
        return;
    if (!wanted)
        return stop_sound();
    pb::AgentCommand command;
    auto start = command.mutable_start_audio();
    start->set_endpoint_id(wanted->endpoint);
    start->set_high_quality(wanted->quality);
    // Always request an internal layout. Only peers advertising their
    // channel count receive that record, including in a mixed session.
    start->set_max_channels(wanted->channels);
    if (console->enqueue(std::move(command))) {
        capture = std::move(wanted);
        events.sound_rate(audio::host_kbps(capture->channels, capture->quality));
    } else {
        capture.reset();
        events.sound_rate(0);
    }
}
void Worker::publish_layouts() {
    for (auto id : std::exchange(events.layout_updates, {})) {
        auto it = connections.find(id);
        if (it == connections.end() || it->second.session.stage() != Stage::Active)
            continue;
        auto &connection = it->second;
        connection.displays.reset();
        connection.live_video.reset();
        notice(id).set_reselect(pb::DisplayRequest{}.SerializeAsString());
    }
}
void Worker::recover(ConnectionId id, Connection &connection, ServiceResponse response) {
    publish_layouts();
    // A compatible restart retains the feed and its outstanding read. Only
    // the displays that actually restarted can send events or receive input.
    if (response.stream_id) {
        require(connection.feed && (response.input_displays & ~connection.feed->video).none());
        connection.stream_id = response.stream_id;
        connection.live_video = response.input_displays;
        connection.displays = response.input_displays;
    }
    for (auto &message : response.messages)
        append(*notice(id).mutable_control(), message, connection.stream_id);
    if (response.reselect)
        notice(id).set_reselect(response.reselect->SerializeAsString());
}
void Worker::console_changed(std::shared_ptr<AgentCommands> agent, const pb::AgentReady &ready) {
    events.console_changed(agent, ready);
    for (auto &[id, connection] : connections) {
        if (connection.session.stage() != Stage::Active)
            continue;
        if (!agent) {
            connection.stream_id = 0;
            connection.live_video.reset();
            connection.displays.reset();
            connection.compatible_audio = false;
        }
        recover(id, connection, events.resume(id));
    }
}
void Worker::attach_console(std::shared_ptr<AgentCommands> agent, const pb::AgentReady *ready) {
    if (!agent || agent == console)
        throw std::invalid_argument("expected a fresh console command queue");
    if (console)
        audio_endpoints(*console, std::nullopt);
    console = std::move(agent);
    clipboard_barriers = 0;
    managed_console = ready != nullptr;
    if (ready)
        console_changed(console, *ready);
    refresh_clipboard();
    refresh_sound();
}
void Worker::audio_endpoints(AgentCommands &source, std::optional<AudioReport> report) {
    if (console.get() != &source)
        return; // A late event from the previous launch.
    if (report) {
        publish_audio(std::move(*report));
    } else {
        stop_sound();
        if (managed_console)
            console_changed({}, {});
        console.reset();
        refresh_clipboard();
        publish_audio(AudioReport(pb::AudioEndpoints{}));
    }
}
void Worker::stream_event(AgentCommands &source, const pb::AgentEvent &event, Time now) {
    if (console.get() != &source)
        return;
    if (event.has_local_input_age_ms()) {
        events.local_input(now - std::chrono::milliseconds(event.local_input_age_ms()));
        return;
    }
    if (event.has_client_file_list()) {
        if (file_owner && file_owner == clipboard_owner && !clipboard_barriers && events.files.allowed() &&
            events.clipboard.from_client() && event.client_file_list().size() <= max_channel_message) {
            pb::UserCommand command;
            command.set_place_client_files(event.client_file_list());
            user_command(command);
        }
        return;
    }
    if (event.has_clipboard()) {
        auto &message = event.clipboard();
        if (message.body_case() == pb::ClipboardMessage::BODY_NOT_SET) {
            if (clipboard_barriers)
                --clipboard_barriers;
        } else if (clipboard_owner && !clipboard_barriers && message.ByteSizeLong() <= max_channel_message) {
            if (events.audit && message.has_request())
                events.audit->clipboard_request(clipboard_owner, false, message);
            notice(clipboard_owner).set_clipboard(message.SerializeAsString());
        }
        return;
    }
    if (event.has_ready()) {
        console_changed(console, event.ready());
        return;
    }
    if (event.has_topology_saved() || event.has_topology_applied() || event.has_topology_restored() ||
        event.has_local_restore_requested() || (event.has_error() && !event.error().stream_id() &&
                                                event.error().code() == pb::ERROR_CODE_DISPLAY_UNAVAILABLE)) {
        events.topology_event(event);
        for (auto &[id, connection] : connections)
            if (connection.session.stage() == Stage::Active)
                recover(id, connection, events.resume(id));
        return;
    }
    if (publish_pointer(event))
        return;
    auto route = [&](const auto &sample, auto deliver) {
        if (!sample.stream_id() || sample.display() >= max_displays)
            return;
        for (auto &[id, connection] : connections) {
            if (connection.session.stage() == Stage::Active && connection.stream_id == sample.stream_id() &&
                connection.live_video.test(sample.display()))
                deliver(id, connection);
        }
    };
    if (event.has_stream_started()) {
        const auto &started = event.stream_started();
        route(started, [&](ConnectionId id, Connection &connection) {
            if (auto status = events.stream_started(id, started)) {
                pb::ControlMessage message;
                *message.mutable_display_status() = std::move(*status);
                append(*notice(id).mutable_control(), message, connection.stream_id);
            }
        });
    } else if (event.has_error()) {
        const auto &error = event.error();
        route(error, [&](ConnectionId id, Connection &connection) {
            pb::ControlMessage message;
            auto *reason = message.mutable_error();
            reason->set_code(error.code());
            reason->set_message(error.message());
            if (error.code() != pb::ERROR_CODE_AGENT_UNAVAILABLE)
                reason->add_displays(error.display());
            if (message.ByteSizeLong() > max_channel_message)
                reason->set_message("the console could not start the display stream");
            // Keep the negotiated track, outstanding media credit, sound
            // and other displays intact. Retire only this start and display.
            connection.live_video.reset(error.display());
            connection.displays.reset(error.display());
            notice(id).mutable_control()->add_messages(message.SerializeAsString());
            recover(id, connection, events.stream_failed(id, error));
        });
    } else if (event.has_encoder_statistics()) {
        const auto &sample = event.encoder_statistics();
        route(sample, [&](ConnectionId id, Connection &) {
            if (auto report = events.statistics(id, sample, now)) {
                pb::ControlMessage message;
                *message.mutable_statistics() = std::move(*report);
                if (message.ByteSizeLong() <= max_channel_message)
                    notice(id).mutable_control()->add_messages(message.SerializeAsString());
            }
        });
    }
}
void Worker::publish_audio(AudioReport report) {
    if (endpoint_message == report.message)
        return;
    endpoint_message = std::move(report.message);
    microphone_cable.reset();
    if (!report.render_id.empty())
        microphone_cable = MicrophoneCable{console, std::move(report.render_id)};
    for (auto &[id, connection] : connections) {
        if (connection.session.stage() != Stage::Active)
            continue;
        auto &out = *notice(id).mutable_control();
        if (connection.microphone && connection.microphone != microphone_cable) {
            connection.stop_microphone();
            unavailable(out, "the host microphone connection closed");
        }
        out.add_messages(*endpoint_message);
    }
}
void Worker::microphone(ConnectionId id, bool on, ipc::Controls &reply) {
    auto &connection = connections.at(id);
    if (!on) {
        connection.stop_microphone();
        return;
    }
    // Session::active checked the input owner. Bind this grant to one
    // console launch so a replacement agent cannot inherit its packets.
    const auto &cable = microphone_cable;
    if (connection.microphone) {
        if (connection.microphone == cable)
            return;
        connection.stop_microphone();
    }
    if (!cable || cable->render_id.empty())
        return unavailable(reply, "this host has no virtual audio cable for the microphone");
    pb::AgentCommand command;
    command.mutable_start_microphone()->set_endpoint_id(cable->render_id);
    if (!cable->agent->enqueue(std::move(command)))
        return unavailable(reply, "the host microphone connection is unavailable");
    connection.microphone = cable;
    auto &session = connection.session;
    events.action(id, MicrophoneStarted{session.fingerprint(), session.account_name(), cable->render_id});
}
void Worker::apply(ConnectionId id, ServiceResponse result, ipc::Controls &reply) {
    publish_layouts();
    auto &connection = connections.at(id);
    if (!result.media && result.input_displays.any()) {
        // Restart a failed display on the same negotiated track.
        require(connection.feed && (result.input_displays & ~connection.feed->video).none());
        connection.displays = result.input_displays;
    }
    if (result.stream_id || result.media) {
        require(result.media || connection.feed);
        connection.stream_id = result.stream_id;
        connection.live_video = result.media ? result.media->video : result.input_displays;
    }
    for (auto &message : result.messages)
        append(reply, message, connection.stream_id);
    if (result.media) {
        require(connection.session.stage() == Stage::Active && connection.verified() &&
                !connection.outstanding);
        connection.waiting_for_media = 0;
        require((result.input_displays & ~result.media->video).none());
        connection.displays = result.input_displays;
        connection.feedback = std::move(result.feedback);
        connection.feed = std::move(result.media);
        connection.compatible_audio = false;
        connection.subscribe();
        auto offer = reply.mutable_offer();
        offer->set_negotiation(connection.begin(Connection::Pending::Confirmation));
        offer->set_signature(signer.sign(dtls(identity::Role::Host, connection.local_fingerprint)));
        if (auto link = direct.find(id); link != direct.end())
            link->second.endpoint->negotiating();
    }
}
void Worker::console_result(ConnectionId id, const pb::ConsoleSignInResult &outcome) {
    auto entry = connections.find(id);
    if (entry == connections.end() || entry->second.session.stage() != Stage::Active)
        return;
    pb::ControlMessage message;
    *message.mutable_console_sign_in_result() = outcome;
    notice(id).mutable_control()->add_messages(message.SerializeAsString());
}
void Worker::controls(ConnectionId id, Actions actions, ipc::Controls &reply) {
    for (auto &action : actions) {
        if (auto outbound = std::get_if<pb::ControlMessage>(&action))
            reply.add_messages(outbound->SerializeAsString());
        else if (auto read = std::get_if<LogsRead>(&action))
            logs(id, std::move(*read), reply);
        else if (auto request = std::get_if<Dispatch>(&action)) {
            auto &command = request->message;
            if (command.has_console_sign_in()) {
                ControlSecrets erase{command};
                auto &session = connections.at(id).session;
                require(session.controls() && events.console_sign_in);
                events.console_sign_in(id, session.fingerprint(), session.device_name(), command.console_sign_in());
                continue;
            }
            if (command.has_microphone()) {
                microphone(id, command.microphone().on(), reply);
                continue;
            }
            if (command.has_gamepad_arrived()) {
                auto &pads = connections.at(id).pads;
                pb::ControlMessage status;
                *status.mutable_gamepad_status() =
                    pads.attach(command.gamepad_arrived().index(), gamepads, motor_wake);
                reply.add_messages(status.SerializeAsString());
                continue;
            }
            if (command.has_gamepad_removed()) {
                connections.at(id).pads.remove(command.gamepad_removed().index());
                continue;
            }
            auto &connection = connections.at(id);
            if (command.has_stream_settings()) {
                const auto &settings = command.stream_settings();
                if (settings.audio_enabled()) {
                    auto channels = connection.session.audio_channels();
                    connection.sound = Sound{settings.audio_endpoint_id(), channels ? channels : 2,
                                             settings.high_audio_quality()};
                } else {
                    connection.sound.reset();
                }
                connection.subscribe();
                refresh_sound();
            }
            apply(id, events.dispatch(id, std::move(request->message)), reply);
        } else {
            if (std::holds_alternative<InputReleased>(action) || std::holds_alternative<End>(action))
                connections.at(id).release_input();
            events.action(id, std::move(action));
        }
    }
}
std::optional<ipc::Reply> Worker::dispatch(const ipc::Request &request, Context context) {
    auto &header = request.header();
    require(header.version() == 1 && header.generation() == generation && header.request() > last_request);
    last_request = header.request();
    expire(context);
    auto id = header.connection();
    auto it = connections.find(id);
    auto stream = direct.find(id);
    ipc::Reply reply;
    *reply.mutable_header() = header;
    // A socket may have closed while its final request crossed the pipe.
    // Allocated IDs are never reused within a generation.
    require(id && id <= last_connection);
    if (broker_attempt && broker_attempt->id == id) {
        auto &attempt = *broker_attempt;
        if (request.has_broker_admit()) {
            reply.set_accepted(false);
            if (attempt.connected && context.policy)
                admit(request.broker_admit(), *context.policy, reply);
            return reply;
        }
        if (request.has_broker_event()) {
            auto &event = request.broker_event();
            if (event.kind() >= ipc::BrokerEvent::CONNECTION && event.kind() <= ipc::BrokerEvent::PROTOCOL) {
                broker_lost(context.now, event.kind());
                reply.mutable_closed();
                return reply;
            }
            if (attempt.answered && event.kind() == ipc::BrokerEvent::UNKNOWN_DEVICE) {
                log::write(log::Level::Warning, "Broker does not know this device origin=" + attempt.address.origin);
                broker_state->publish({BrokerStatus::Stopped, Time::max(),
                                       "The broker no longer knows this device. Enroll again."});
                broker_attempt.reset();
                reply.mutable_closed();
                return reply;
            }
            if (attempt.answered && !attempt.connected && event.kind() == ipc::BrokerEvent::WELCOME &&
                !event.device_id().empty() && event.device_id().size() <= 4096 &&
                std::ranges::none_of(event.device_id(), [](unsigned char ch) { return ch < 32 || ch == 127; })) {
                last_broker_failure.clear();
                log::write(log::Level::Info, "Broker connected origin=" + attempt.address.origin +
                           " device_id=" + event.device_id());
                attempt.connected = context.now;
                broker_state->publish({BrokerStatus::Connected});
                auto snapshot = reply.mutable_broker_snapshot();
                for (auto &[key, connection] : connections)
                    if (connection.session.brokered())
                        snapshot->add_session_ids(connection.broker_session_id);
                *snapshot->mutable_presence() = broker_presence();
                return reply;
            }
        }
        auto &challenge = request.broker_challenge();
        if (!attempt.answered && challenge.role() == ipc::BrokerChallenge::HOST &&
            challenge.protocol_major() == protocol_major && challenge.origin() == attempt.address.origin) {
            // Profile validates canonical base64 and the 32-byte nonce before signing.
            // A rejected challenge or unavailable signer ends only this dial.
            try {
                broker::Profile profile{signer, wire::DeviceRole::Host, broker_host, "windows"};
                auto auth = profile.authenticate(attempt.address, challenge.nonce());
                reply.set_broker_authentication(auth.dump());
                attempt.answered = true;
                return reply;
            } catch (const std::exception &error) {
                log::write(log::Level::Warning, "broker authentication failed: " + arc::diagnostic(error));
            }
        }
        broker_lost(context.now, request.has_close() ? ipc::BrokerEvent::CONNECTION : ipc::BrokerEvent::PROTOCOL);
        reply.mutable_closed();
        return reply;
    }
    if (request.has_close() || (it == connections.end() && stream == direct.end()) ||
        (it != connections.end() && it->second.session.stage() == Stage::Ended)) {
        std::string refused;
        if (request.close().has_refused_major()) {
            auto report = check_version(request.close().refused_major(), 0);
            require(report.has_value());
            refused = refusal(*report);
        }
        disconnect(id, context.now, !request.close().ended(), refused);
        reply.mutable_closed();
        return reply;
    }
    if (stream != direct.end()) {
        auto &link = stream->second;
        if (link.departure != ipc::NO_DEPARTURE) {
            // A request can cross the service's notice. Deny the operation
            // and let the session thread finish signaling on the same socket.
            if (!request.has_direct_write()) {
                reply.set_departure(link.departure);
                return reply;
            }
            if (request.direct_write().size() > link.remaining) {
                disconnect(id, context.now);
                reply.mutable_closed();
                return reply;
            }
            link.remaining -= request.direct_write().size();
        }
        if (request.has_direct_read()) {
            link.endpoint->read(header);
            return {};
        }
        if (request.has_direct_write()) {
            require(!request.direct_write().empty() &&
                    request.direct_write().size() <= arc::ipc::plaintext_limit);
            link.endpoint->write(header, request.direct_write());
            return {};
        }
        if (request.has_upgraded()) {
            require(!link.upgraded);
            link.upgraded = true;
            link.endpoint->upgraded();
            reply.set_accepted(true);
            return reply;
        }
        if (request.has_identify()) {
            auto &encoded = request.identify().public_key();
            require(link.upgraded && it == connections.end() && encoded.size() <= 128);
            auto key = identity::PublicKey::parse(encoded);
            if (events.audit)
                events.audit->begin(id, key.fingerprint(), link.endpoint->origin);
            connections.try_emplace(id, std::move(key), access, link.policy,
                                    signer.public_key().fingerprint(), std::move(link.address),
                                    events.wake_addresses ? events.wake_addresses() : std::vector<std::string>{});
            link.endpoint->identified();
            reply.mutable_permit()->set_negotiation(permit_answer(id));
            return reply;
        }
    }
    require(it != connections.end());
    auto &connection = it->second;
    if (request.has_answer()) {
        const auto &answer = request.answer();
        require(connection.pending == Connection::Pending::Answer &&
                answer.negotiation() == connection.negotiation && answer.peer_signature().size() <= 128);
        require(connection.admitted_fingerprint.empty() || connection.admitted_fingerprint == answer.peer_fingerprint());
        require(connection.peer.verify(dtls(identity::Role::Client, answer.peer_fingerprint()),
                                       answer.peer_signature()));
        connection.pending = Connection::Pending::None;
        reply.set_answer_signature(signer.sign(dtls(identity::Role::Host, answer.local_fingerprint())));
        if (!connection.verified() && stream != direct.end())
            stream->second.endpoint->verified();
        connection.local_fingerprint = answer.local_fingerprint();
        connection.peer_fingerprint = answer.peer_fingerprint();
        return reply;
    }
    require(connection.verified());
    if (request.has_confirm()) {
        auto &proof = request.confirm();
        require(connection.pending == Connection::Pending::Confirmation &&
                connection.negotiation == proof.negotiation() &&
                connection.peer_fingerprint == proof.peer_fingerprint() &&
                proof.peer_signature().size() <= 128 &&
                connection.peer.verify(dtls(identity::Role::Client, connection.peer_fingerprint),
                                       proof.peer_signature()));
        connection.pending = Connection::Pending::None;
        connection.audio_confirmed = connection.feed && connection.feed->audio;
        if (stream != direct.end())
            stream->second.endpoint->confirmed();
        reply.set_accepted(true);
        return reply;
    }
    switch (request.operation_case()) {
    case ipc::Request::kMappingNotice: {
        const auto &notice = request.mapping_notice();
        if (notice.renewal_failed())
            log::write(log::Level::Warning, "router mapping renewal failed for connection " +
                                               std::to_string(id) + ", retrying");
        if (notice.endpoint_changed())
            log::write(log::Level::Warning, "router mapping endpoint changed for connection " + std::to_string(id));
        reply.set_accepted(true);
        break;
    }
    case ipc::Request::kResumeDisplay:
        require(connection.session.stage() == Stage::Active && connection.pending == Connection::Pending::None);
        apply(id, events.reselect(id), *reply.mutable_control());
        break;
    case ipc::Request::kControl: {
        const auto &bytes = request.control();
        pb::ControlMessage message;
        ControlSecrets erase{message};
        require(!bytes.empty() && bytes.size() <= 64 * 1024 && message.ParseFromString(bytes));
        auto &session = connection.session;
        if (session.brokered() && message.has_sign_in() && message.sign_in().has_attended())
            message.mutable_sign_in()->mutable_attended()->set_requester_name(connection.broker_account);
        auto before = session.stage();
        bool controlled = session.controls();
        auto actions = before == Stage::SignIn && message.has_sign_in() && !may_join(id, context)
                           ? session.busy(message.sign_in().method_case(), context.now)
                           : session.handle(std::move(message), context);
        const bool brokered = session.brokered();
        changed(id, before, controlled, std::move(actions), context, *reply.mutable_control());
        // Removing access retires the requester before this reply crosses IPC.
        if (brokered && !connections.contains(id))
            reply.mutable_closed();
        break;
    }
    case ipc::Request::kVideoFeedback: {
        const auto &feedback = request.video_feedback();
        const bool allowed = connection.session.stage() == Stage::Active &&
                             connection.pending == Connection::Pending::None && connection.feedback &&
                             feedback.loss_fraction() >= 0 && feedback.loss_fraction() <= 1 &&
                             feedback.reserve() >= 0 && feedback.reserve() <= 1 &&
                             connection.feed && feedback.display() < connection.feed->video.size() &&
                             connection.feed->video.test(feedback.display());
        if (allowed)
            connection.feedback(feedback);
        reply.set_accepted(allowed);
        break;
    }
    case ipc::Request::kPresence:
        reply.set_accepted(presence(id, request.presence()));
        break;
    case ipc::Request::kInput: {
        auto &bytes = request.input();
        require(bytes.size() <= 64 * 1024);
        auto batch = InputBatch::decode({reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size()});
        auto permitted = [&](const Input &record) {
            if (!connection.session.permits(record))
                return false;
            switch (record.kind) {
            case Input::PointerMove:
            case Input::ButtonDown:
            case Input::PenMove:
            case Input::Touch:
                return connection.displays.test(record.display);
            case Input::RelativeMove:
            case Input::Wheel:
                return connection.displays.any();
            default:
                // Keys and text have no display. Key/button up, pen leave,
                // release-all and the empty touch frame must survive its loss.
                return true;
            }
        };
        bool allowed = connection.session.controls() && std::ranges::all_of(batch.records(), permitted);
        if (allowed) {
            activity(id, context.now);
            batch.restrict_releases(connection.displays);
            events.input(id, batch.records());
        }
        reply.set_accepted(allowed);
        break;
    }
    case ipc::Request::kFiles:
        require(!request.files().empty() && request.files().size() <= max_channel_message);
        receive_file(id, request.files(), reply);
        break;
    case ipc::Request::kFilesConsumed: {
        bool current = helper && file_owner == id && connection.session.controls() &&
                       request.files_consumed() == grant && awaiting_file;
        if (current) {
            ipc::UserPacket packet;
            packet.set_grant(grant);
            packet.set_consumed(true);
            current = helper->enqueue(std::move(packet));
            awaiting_file = !current;
        }
        reply.set_accepted(current);
        break;
    }
    case ipc::Request::kClipboard:
    case ipc::Request::kClipboardConsumed: {
        auto current = console && clipboard_owner == id && connection.session.controls();
        pb::AgentCommand command;
        auto message = command.mutable_clipboard();
        if (request.has_clipboard()) {
            current = current && message->ParseFromString(request.clipboard()) && clipboard_allowed(*message);
            if (current && events.audit && message->has_request())
                events.audit->clipboard_request(id, true, *message);
        } else {
            current = current && request.clipboard_consumed() && !clipboard_barriers;
        }
        if (current && !console->enqueue(std::move(command)))
            reply.set_bulk_busy(true);
        else
            reply.set_accepted(current);
        break;
    }
    case ipc::Request::kMicrophonePacket: {
        const auto &bytes = request.microphone_packet();
        require(!bytes.empty() && bytes.size() <= arc::ipc::microphone_packet_limit);
        bool allowed = connection.microphone && connection.session.controls();
        if (allowed) {
            pb::AgentCommand command;
            command.set_microphone_packet(bytes);
            if (connection.microphone != microphone_cable ||
                !connection.microphone->agent->enqueue(std::move(command))) {
                connection.stop_microphone();
                unavailable(*notice(id).mutable_control(), "the host microphone connection closed");
                allowed = false;
            }
        }
        reply.set_accepted(allowed);
        break;
    }
    case ipc::Request::kGamepadState: {
        const auto &bytes = request.gamepad_state();
        pb::GamepadMessage message;
        require(bytes.size() <= 64 * 1024 && message.ParseFromString(bytes) && message.has_state());
        const auto &state = message.state();
        bool changed = false;
        if (connection.session.controls()) {
            try {
                changed = connection.pads.apply(state);
            } catch (const std::system_error &error) {
                connection.pads.remove(state.index());
                pb::ControlMessage failed;
                auto status = failed.mutable_gamepad_status();
                status->set_index(state.index());
                status->set_emulated(pb::GAMEPAD_KIND_XBOX);
                status->set_message(arc::diagnostic(error));
                log::write(log::Level::Warning, "lost controller slot " + std::to_string(state.index()) +
                                                    ": " + status->message());
                reply.mutable_control()->add_messages(failed.SerializeAsString());
                break;
            }
        }
        if (changed) {
            activity(id, context.now);
            events.action(id, GamepadActivity{state.index()});
        }
        reply.set_accepted(changed);
        break;
    }
    case ipc::Request::kReadMedia:
        read_media(id, connection, reply, request.read_media().audio_only());
        break;
    case ipc::Request::kMediaConsumed: {
        auto consumed = request.media_consumed();
        require(consumed && !connection.sending && consumed <= connection.outstanding);
        if (connection.feed)
            require(consumed == connection.outstanding);
        connection.outstanding -= consumed;
        reply.set_accepted(true);
        break;
    }
    default:
        throw std::invalid_argument("unsupported worker operation");
    }
    return reply;
}
std::optional<std::string> Worker::receive(std::string_view data, Context context) {
    try {
        // Service-bound messages carry commands only. Bulk video travels in
        // the other direction and has its own credit window.
        require(running() && data.size() <= arc::ipc::worker_request_limit);
        auto request = unframe<ipc::Request>(data);
        std::optional<Wipe<std::string>> erase;
        if (request.has_control())
            erase.emplace(*request.mutable_control());
        require(data.size() <= 65 * 1024 || request.has_files());
        auto reply = dispatch(request, context);
        if (!reply)
            return {};
        return frame(*reply);
    } catch (...) {
        stop();
        throw;
    }
}
void Worker::stop() noexcept {
    stop_sound();
    helper.reset();
    generation = 0;
    broker_attempt.reset();
    notices.clear();
    prompt.reset();
    for (auto &[id, link] : direct)
        link.endpoint->cancel();
    direct.clear();
    while (!connections.empty()) {
        auto id = connections.begin()->first;
        // An abrupt worker exit removes the session's active resume grant.
        connections.erase(connections.begin());
        if (events.audit)
            events.audit->end(id, "Network worker stopped");
        events.release(id);
    }
}
} // namespace arc::host
