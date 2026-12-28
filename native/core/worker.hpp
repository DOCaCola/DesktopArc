// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "signin.hpp"
#include "broker_state.hpp"
#include "session_audit.hpp"
#include "gamepad_host.hpp"
#include "worker.pb.h"
#include "worker_channel.hpp"
#include "agent_media.hpp"
#include "agent_commands.hpp"
#include <functional>
#include <filesystem>
#include <bitset>
#include <set>
#include <utility>

namespace arc::host {
namespace ipc = desktoparc::worker::v1;
using ConnectionId = uint64_t;

// The owner runs on the service thread. No method is exposed to the worker
// except the framed request path. Native resource ownership remains outside
// the IPC decoder, including input release and socket shutdown.
struct ServiceResponse {
    std::vector<pb::ControlMessage> messages;
    std::optional<MediaFeed> media;
    // The service chooses the input destinations independently of viewing.
    std::bitset<256> input_displays{};
    std::function<void(const ipc::VideoFeedback &)> feedback{};
    uint64_t stream_id = 0;
    std::optional<pb::DisplayRequest> reselect{};
};
struct MicrophoneCable {
    std::shared_ptr<AgentCommands> agent;
    std::string render_id;
    bool operator==(const MicrophoneCable &) const = default;
};
// Construct on the console event reader before posting to the service.
class AudioReport {
    friend class Worker;
    std::string message, render_id;

  public:
    explicit AudioReport(pb::AudioEndpoints);
};
// Own this on the event reader for the lifetime of one console launch.
// Destroying it on disconnect or a parse error also withdraws the route.
class ConsoleEvents {
    std::function<void(std::optional<AudioReport>)> update;

  public:
    explicit ConsoleEvents(std::function<void(std::optional<AudioReport>)> submit)
        : update(std::move(submit)) {}
    ConsoleEvents(const ConsoleEvents &) = delete;
    ConsoleEvents &operator=(const ConsoleEvents &) = delete;
    ~ConsoleEvents() { update(std::nullopt); }
    bool dispatch(pb::AgentEvent &);
};
struct UserCommands {
    virtual ~UserCommands() = default;
    virtual std::optional<std::string> unlocked_user() const = 0;
    virtual bool enqueue(ipc::UserPacket) = 0;
};
struct ServiceEvents {
    SessionAudit *audit = nullptr;
    std::function<void(ConnectionId, const Fingerprint &, const std::string &, const pb::ConsoleSignIn &)>
        console_sign_in;
    std::function<std::vector<std::string>()> wake_addresses;
    // A shared display change can require offers on other connections.
    // Their own session threads serialize negotiation with outstanding reads.
    std::set<ConnectionId> layout_updates;
    pb::UserFilePolicy files;
    bool attended_helper = false;
    virtual void file_report(ConnectionId, const pb::FileTransferReport &) {}
    GamepadFactory gamepad_factory;
    pb::ClipboardSettings clipboard;
    std::filesystem::path log_directory;
    virtual ~ServiceEvents() = default;
    virtual ServiceResponse dispatch(ConnectionId, pb::ControlMessage) = 0;
    virtual void action(ConnectionId, Action) = 0;
    virtual void input(ConnectionId, std::span<const Input>) = 0;
    // Serialized on the service thread, including agent replacement while
    // a connection still owns its negotiated tracks.
    virtual void console_changed(std::shared_ptr<AgentCommands>, const pb::AgentReady &) {}
    virtual void sound_rate(unsigned) {}
    virtual void local_input(Time) {}
    virtual ServiceResponse resume(ConnectionId) { return {}; }
    virtual ServiceResponse reselect(ConnectionId) { return {}; }
    virtual std::optional<pb::DisplayStatus> stream_started(ConnectionId, const pb::StreamStarted &) {
        return std::nullopt;
    }
    virtual ServiceResponse stream_failed(ConnectionId, const pb::AgentError &) { return {}; }
    virtual std::optional<pb::HostStatistics> statistics(ConnectionId, const pb::EncoderStatistics &, Time) {
        return std::nullopt;
    }
    virtual void topology_event(const pb::AgentEvent &) {}
    virtual Time display_deadline() const { return Time::max(); }
    virtual void expire_displays(Time) {}
    virtual bool shutdown_displays() { return true; }
    virtual void release(ConnectionId) noexcept = 0;
    virtual void ending(ConnectionId id, bool, Time) { release(id); }
};

// All operations and completions run on the service owner thread. A read
// or write completes later with the original request header.
struct DirectEndpoint {
    std::string origin;
    virtual ~DirectEndpoint() = default;
    virtual void read(ipc::Header) = 0;
    virtual void write(ipc::Header, std::string) = 0;
    virtual void upgraded() = 0;
    virtual void identified() = 0;
    virtual void verified() = 0;
    virtual void negotiating() = 0;
    virtual void confirmed() = 0;
    // Claim a pending read for the departure reply. Zero means the session
    // thread is free to receive an unsolicited departure.
    virtual uint64_t ending() = 0;
    virtual void cancel() noexcept = 0;
};
struct BrokerSession {
    ConnectionId link;
    std::string id, account_name;
};
class Worker {
    struct Direct {
        std::shared_ptr<DirectEndpoint> endpoint;
        pb::Hello policy;
        std::string address;
        bool upgraded = false;
        ipc::Departure departure = ipc::NO_DEPARTURE;
        size_t remaining = 0;
    };
    struct Sound {
        std::string endpoint;
        uint32_t channels;
        bool quality;
        bool operator==(const Sound &) const = default;
    };
    struct Connection {
        identity::PublicKey peer;
        Session session;
        std::string broker_session_id, broker_account, admitted_fingerprint;
        HostGamepads pads;
        std::optional<MicrophoneCable> microphone;
        void release_input();
        ~Connection() { stop_microphone(); }
        void stop_microphone() noexcept;
        std::chrono::seconds idle{};
        Time last_input{}, cutoff = Time::max();
        pb::SessionEndReason warned = pb::SESSION_END_REASON_UNSPECIFIED;
        std::pair<Time, pb::SessionEndReason> limit() const;
        Time deadline() const;
        uint64_t negotiation = 0;
        enum class Pending { None, Answer, Confirmation };
        Pending pending = Pending::None;
        std::string local_fingerprint, peer_fingerprint;
        bool verified() const { return !peer_fingerprint.empty(); }
        uint64_t begin(Pending);
        std::optional<MediaFeed> feed;
        uint64_t stream_id = 0;
        std::bitset<256> live_video;
        std::function<void(const ipc::VideoFeedback &)> feedback;
        std::optional<Sound> sound;
        bool compatible_audio = false;
        bool audio_confirmed = false;
        void subscribe();
        bool accepts(const arc::ipc::Frame &);
        uint64_t waiting_for_media = 0;
        std::shared_ptr<const arc::ipc::Frame> sending;
        size_t offset = 0, outstanding = 0;
        std::bitset<256> displays;
        Connection(identity::PublicKey, Access &, const pb::Hello &, Fingerprint, std::optional<std::string>,
                   std::vector<std::string>, bool brokered = false);
    };
    struct BrokerAttempt;
    std::unique_ptr<BrokerAttempt> broker_attempt;
    std::shared_ptr<BrokerState> broker_state;
    std::string broker_host, last_broker_failure;
    Time broker_retry = Time::max();
    std::chrono::seconds broker_delay{1};
    ConnectionId broker_configuration = 0;
    void admit(const ipc::BrokerAdmit &, const pb::Hello &, ipc::Reply &);
    void dial_broker();
    void broker_lost(Time, ipc::BrokerEvent::Kind = ipc::BrokerEvent::CONNECTION);
    ipc::BrokerPresence broker_presence() const;
    void publish_presence();
    void stop_broker();
    const identity::Device &signer;
    Access &access;
    ServiceEvents &events;
    std::shared_ptr<AgentCommands> console;
    bool managed_console = false;
    void recover(ConnectionId, Connection &, ServiceResponse);
    void console_changed(std::shared_ptr<AgentCommands>, const pb::AgentReady &);
    std::optional<MicrophoneCable> microphone_cable;
    std::optional<Sound> capture;
    void refresh_sound();
    std::shared_ptr<UserCommands> helper;
    ConnectionId file_owner = 0;
    uint64_t grant = 0;
    bool awaiting_file = false;
    std::set<std::pair<bool, uint64_t>> transfers;
    void receive_file(ConnectionId, const std::string &, ipc::Reply &);
    void cancel_files();
    void refresh_files();
    bool user_command(const pb::UserCommand &, bool watch = false);
    bool ask(const Approval &, Time);
    void close_prompt();
    ConnectionId clipboard_owner = 0;
    unsigned clipboard_barriers = 0;
    void refresh_clipboard();
    void publish_layouts();
    bool clipboard_allowed(pb::ClipboardMessage &) const;
    void stop_sound() noexcept;
    std::optional<std::string> endpoint_message;
    void publish_audio(AudioReport);
    // The agent reports only changes. A client that signs in later needs these.
    std::optional<std::string> cursor, capture_hint, lock_keys;
    bool publish_pointer(const pb::AgentEvent &);
    std::function<void()> motor_wake;
    std::function<void(ConnectionId, uint64_t)> media_wake;
    GamepadFactory gamepads;
    bool enable_gamepads(const pb::Hello &policy);
    uint64_t generation, last_request = 0;
    ConnectionId last_connection = 0;
    uint64_t last_prompt = 0;
    struct Prompt {
        ConnectionId connection;
        ApprovalId id;
        Time deadline;
        std::string account;
    };
    std::optional<Prompt> prompt;
    std::vector<ipc::Reply> notices;
    ipc::Reply &notice(ConnectionId);
    bool may_join(ConnectionId, Context &) const;
    void retire(ConnectionId, ipc::Departure);
    void activity(ConnectionId, Time);
    void participants(ConnectionId recipient = 0, ipc::Controls *response = nullptr);
    void changed(ConnectionId, Stage before, bool controlled, Actions, Context, ipc::Controls &);
    bool presence(ConnectionId, const std::string &);
    std::map<ConnectionId, Connection> connections;
    std::map<ConnectionId, Direct> direct;
    ConnectionId allocate();
    std::optional<ipc::Reply> dispatch(const ipc::Request &, Context);
    void read_media(ConnectionId, Connection &, ipc::Reply &, bool audio_only);
    void microphone(ConnectionId, bool on, ipc::Controls &);
    void apply(ConnectionId, ServiceResponse, ipc::Controls &);
    void controls(ConnectionId, Actions, ipc::Controls &);
    void logs(ConnectionId, LogsRead, ipc::Controls &);

  public:
    static constexpr size_t media_window = arc::ipc::media_window;
    Worker(uint64_t generation, const identity::Device &, Access &, ServiceEvents &);
    ~Worker();
    Worker(const Worker &) = delete;
    Worker &operator=(const Worker &) = delete;
    ConnectionId open(identity::PublicKey peer, const pb::Hello &policy, std::optional<std::string> address,
                      std::optional<BrokerSession> broker_link = {});
    void console_result(ConnectionId, const pb::ConsoleSignInResult &);
    void start_broker(std::shared_ptr<BrokerState>, std::string host_name);
    void set_broker(std::shared_ptr<BrokerState>, std::string host_name);
    ConnectionId attach(std::shared_ptr<DirectEndpoint>, pb::Hello, std::string address);
    void disconnect(ConnectionId, Time, bool lost = true, std::string_view refused = {});
    void shutdown_clients();
    bool departing() const;
    void attach_console(std::shared_ptr<AgentCommands>, const pb::AgentReady *ready = nullptr);
    void audio_endpoints(AgentCommands &, std::optional<AudioReport>);
    void stream_event(AgentCommands &, const pb::AgentEvent &, Time now);
    void user_event(std::shared_ptr<UserCommands>, const ipc::UserPacket &, Context);
    // Only the service can resolve a prompt. IDs are unique across worker restarts.
    bool answer(ApprovalId, std::variant<Allow, Deny>, Context);
    Time deadline() const;
    void expire(Context);
    // Drain on the service thread after each command, approval or disconnect.
    std::vector<ipc::Reply> take_notices() { return std::exchange(notices, {}); }
    void on_media(std::function<void(ConnectionId, uint64_t)> notify) { media_wake = std::move(notify); }
    void media_ready(ConnectionId, uint64_t request);
    void on_motors(std::function<void()> notify) { motor_wake = std::move(notify); }
    Time feedback(Time now, const std::function<void(ConnectionId, const pb::GamepadMessage &)> &);
    uint64_t permit_answer(ConnectionId);
    void select_displays(ConnectionId, std::span<const uint8_t>);
    bool reserve_media(ConnectionId, size_t, bool audio_only = false);
    std::optional<std::string> receive(std::string_view framed, Context);
    void stop() noexcept;
    bool running() const { return generation != 0; }
};
} // namespace arc::host
