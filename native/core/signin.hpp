// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "identity.hpp"
#include "session.hpp"
#include <deque>
#include <functional>
#include <map>
#include <variant>

namespace arc::host {
inline constexpr auto resume_window = std::chrono::seconds(60);
using Time = std::chrono::steady_clock::time_point;
using identity::Fingerprint;
namespace pb = desktoparc::v1;
struct Account {
    std::string name;
    pb::Role role;
};
struct Failure {
    pb::SignInFailure code;
    std::string message;
};
using Verify =
    std::function<std::variant<Account, Failure>(std::string_view user, std::string_view password)>;
struct Pairing {
    Account account;
    std::string name;
    uint64_t paired_at;
};
// Owned by the host event loop. Each connection shares the same records.
class Access {
    struct Attempts {
        std::deque<Time> failures;
        Time until{};
    };
    struct Grant {
        Fingerprint device;
        Account account;
        std::string participant;
        Time start;
        std::optional<Time> until;
        bool brokered;
    };
    std::map<std::string, Grant> grants;
    std::map<std::string, Attempts> attempts;
    using Records = std::map<std::string, Pairing>;
    Records pairings;
    static std::string serialize(const Records &);
    void commit(Records);
    std::function<void(std::string_view)> persist;
    Verify verify;
    friend class Session;

  public:
    explicit Access(Verify fn) : verify(std::move(fn)) {}
    Access(Verify fn, std::function<void(std::string_view)> save)
        : persist(std::move(save)), verify(std::move(fn)) {}
    void pair(Fingerprint, Pairing);
    void revoke(Fingerprint);
    const Pairing *paired(Fingerprint) const;
    std::string serialize() const;
    void restore(std::string_view);
    bool pending(Time) const;
    void purge(Time);
    void forget_broker_grants();
};
enum class Stage { Hello, SignIn, Approval, Active, Ended };
struct ApprovalId {
    uint64_t generation, serial;
    bool operator==(const ApprovalId &) const = default;
};
struct Approval {
    std::string requester, device;
    Fingerprint key;
    bool control;
    Time deadline;
    ApprovalId id{};
};
struct Allow {
    std::string account;
    bool control;
};
enum class Deny { Declined, Timeout, Busy, Absent };
using Method = pb::SignIn::MethodCase;
struct SignedIn {
    Account account;
    Method method;
    Time start;
    pb::Hello client_hello;
};
struct Denied {
    Method method;
    Failure reason;
};
struct InputReleased {};
struct GamepadActivity {
    uint32_t index;
};
struct AccessRemoved {
    Fingerprint device;
    std::string name;
};
struct MicrophoneStarted {
    Fingerprint device;
    std::string account, endpoint;
};
struct LogsRead {
    Fingerprint device;
    std::string account;
};
struct Dispatch {
    pb::ControlMessage message;
};
struct End {
    pb::ErrorReport report;
};
using Action = std::variant<pb::ControlMessage, SignedIn, Denied, Approval, Dispatch, AccessRemoved, LogsRead,
                            InputReleased, GamepadActivity, MicrophoneStarted, End>;
using Actions = std::vector<Action>;
struct Context {
    Time now;
    uint64_t unix_seconds;
    bool in_use = false;
    bool input_available = true;
    bool session_joining = true;
    uint32_t idle_seconds = 0, session_seconds = 0;
    const pb::Hello *policy = nullptr; // Current service policy for new broker admissions.
};
class Session {
    Access &access;
    pb::Hello host;
    std::vector<std::string> macs;
    Fingerprint host_id;
    identity::PublicKey client;
    Fingerprint device;
    std::vector<std::string> limits;
    std::string challenge, name, token, participant_name;
    Stage state = Stage::Hello;
    pb::Hello client_hello;
    Account account{"", pb::ROLE_UNSPECIFIED};
    bool owns_input = false;
    bool via_broker;
    std::optional<Approval> approval;
    Actions login(const pb::SignIn &, Context);
    Actions accept(Method, const Account &, std::string participant, Time, Context);
    Actions reject(Method, Failure, bool, Time);
    unsigned locked(Time) const;
    Actions active(pb::ControlMessage, Context);
    bool allowed() const;

  public:
    Session(Access &, pb::Hello host, std::vector<std::string> macs, Fingerprint host_id,
            identity::PublicKey client, std::optional<std::string> address, bool brokered = false);
    bool brokered() const { return via_broker; }
    ~Session();
    Session(const Session &) = delete;
    Session &operator=(const Session &) = delete;
    const std::string &device_name() const { return client_hello.device_name(); }
    uint32_t audio_channels() const { return client_hello.audio_channels(); }
    Stage stage() const { return state; }
    bool controls() const { return state == Stage::Active && owns_input && allowed(); }
    bool permits(const Input &record) const {
        switch (record.kind) {
        case Input::PenMove:
        case Input::PenLeave:
            return host.pen_input();
        case Input::Touch:
        case Input::TouchFrame:
            return host.touch_input();
        default:
            return true;
        }
    }
    const std::string &account_name() const { return account.name; }
    const Fingerprint &fingerprint() const { return device; }
    pb::Participant participant(uint32_t id) const;
    Actions busy(Method, Time);
    Actions handle(pb::ControlMessage, Context);
    Actions answer(std::variant<Allow, Deny>, Context);
    Actions input(bool);
    void finish(Time);
};
} // namespace arc::host
