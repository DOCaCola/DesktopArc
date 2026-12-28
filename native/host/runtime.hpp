// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "config.hpp"
#include "session_audit.hpp"
#include <map>
#include "host_identity.hpp"
#include "paired.hpp"
#include <fstream>
#include <mutex>

namespace arc::host {
class Audit final : public SessionAudit {
    struct Peer {
        std::string device, origin, name, account;
        Time started;
        bool connected = false;
    };
    std::map<uint64_t, Peer> peers;
    uint64_t controller = 0;
    std::mutex writer;
    std::ofstream output;
    void append(std::string);

  public:
    explicit Audit(const std::filesystem::path &data);
    void begin(uint64_t, const Fingerprint &, std::string origin) override;
    void connected(uint64_t, const std::string &name) override;
    void end(uint64_t, std::string_view reason) override;
    void owner(uint64_t) override;
    void approval(uint64_t, std::string_view outcome) override;
    void clipboard_request(uint64_t, bool to_client, const pb::ClipboardMessage &) override;
    void secure_attention(uint64_t) override;
    void restore() override;
    void action(uint64_t, const Action &) override;
    void file(uint64_t, const pb::FileTransferReport &) override;
    // The provider can finish after the requesting peer or worker is gone.
    struct ConsoleRequest { std::string device, name, user; };
    void console(const ConsoleRequest &, const pb::ConsoleSignInResult *result = nullptr);
    void lifecycle(bool started);
};

// Opening a host is intentionally separate from provisioning an identity.
// A missing or unreadable key blocks startup, even on a previously empty host.
struct InstalledHost {
    HostConfig config;
    identity::HostIdentity identity;
    Access access;
    Audit audit;
    using Open = std::function<identity::HostIdentity(const std::filesystem::path &)>;
    InstalledHost(const std::filesystem::path &, Verify, Open = identity::HostIdentity::open);
};
Context session_context(const HostConfig &, Time now, Time local, uint64_t unix_seconds);
void configure_greeting(pb::Hello &, const HostConfig &, std::string computer);
} // namespace arc::host
