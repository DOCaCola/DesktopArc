// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "stream_session.hpp"
#include "ice.hpp"
#include "link.hpp"
#include "turn.hpp"
#include "direct.hpp"
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <thread>

namespace arc::client {
broker::Profile client_profile(const identity::Device &, const std::string &name);
void open_tunnel(boost::asio::ip::tcp::socket &, const broker::Address &, const rtc::ProxyServer &);

// Authentication, first directory and resume are under the setup deadline.
// After that the same cancellation token interrupts an active connection.
void visit_link(const BrokerRoute &, const broker::Profile &, std::stop_token,
                const std::function<broker::Json(const broker::Json &)> &resume,
                const std::function<void(broker::Link &, broker::Json)> &connected);

struct AccountHost {
    std::string id, name, platform;
    identity::PublicKey key;
    bool online;
    std::optional<uint64_t> last_seen;
    std::vector<std::string> users;
    uint32_t user_count;
};
class AccountEvents {
  public:
    virtual ~AccountEvents() = default;
    virtual void connecting() = 0;
    virtual void connected(const AccountInfo &) = 0;
    virtual void hosts(const std::vector<AccountHost> &) = 0;
    virtual void removed() = 0;
    virtual void failed(const std::string &) = 0;
};

struct BrokerChannel;
struct BrokerSessionLost : std::runtime_error {
    using std::runtime_error::runtime_error;
};

class BrokerSession {
    friend class BrokerAccount;
    BrokerAccount &account;
    std::shared_ptr<BrokerChannel> channel;
    BrokerSession(BrokerAccount &, std::shared_ptr<BrokerChannel>);

  public:
    BrokerSession(const BrokerSession &) = delete;
    BrokerSession &operator=(const BrokerSession &) = delete;
    ~BrokerSession();
    const identity::PublicKey &host_key() const;
    ice::Options options() const;
    void send(std::string_view);
    void finish(std::string_view reason, bool wait) noexcept;
    std::optional<std::string> receive(std::stop_token);
};

// One authenticated device owns one broker WebSocket. The account thread
// delivers directory snapshots and routes replies to waiting streams.
// Network I/O and application callbacks run outside the state mutex.
class BrokerAccount {
    friend class BrokerSession;
    using Json = broker::Json;
    using Channel = std::shared_ptr<BrokerChannel>;
    struct Packet {
        std::string text;
        std::string closing;
        uint32_t request;
    };
    const broker::Profile profile;
    std::string device_id;
    BrokerRoute route;
    AccountEvents *events;
    std::mutex mutex;
    std::condition_variable_any changed;
    std::map<std::string, AccountHost> directory;
    std::map<uint32_t, Channel> pending;
    std::map<std::string, Channel> sessions;
    uint32_t next_request = 0;
    std::deque<Packet> outgoing;
    size_t queued = 0;
    broker::Link *link = nullptr;
    std::stop_source attempt;
    bool leaving = false;
    std::exception_ptr terminal;
    std::jthread worker;

    void run(std::stop_token);
    void serve(broker::Link &, Json);
    Json resume(const Json &welcome);
    std::optional<std::string> next();
    void delivered();
    void receive(Json);
    void update(Json);
    const AccountHost &find(std::string_view) const;
    void enqueue(std::string text, std::string closing = {}, uint32_t request = 0);
    void end(const std::string &id, std::string_view reason);
    void retire(const Channel &, std::exception_ptr);
    void close(const Channel &, std::string_view reason, bool wait) noexcept;

  public:
    // The command-line probe has no observer and reports the first link error.
    BrokerAccount(broker::Profile, BrokerRoute, AccountEvents *events);
    ~BrokerAccount();
    const broker::Profile &device_profile() const { return profile; }
    void set_network(broker::Mode, std::optional<std::string> proxy);
    void sign_out();
    BrokerSession open(std::string_view host, std::optional<identity::Fingerprint>,
                       std::optional<std::string> bind, Clock::time_point deadline, std::stop_token,
                       bool resuming = false);
};
} // namespace arc::client
