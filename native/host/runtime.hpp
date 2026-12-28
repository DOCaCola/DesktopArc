// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "config.hpp"
#include "host_identity.hpp"
#include "paired.hpp"
#include <fstream>

namespace arc::host {
class Audit {
    std::ofstream output;
    void append(std::string);

  public:
    explicit Audit(const std::filesystem::path &data);
    void action(uint64_t client, const Action &);
    void file(uint64_t client, const pb::FileTransferReport &);
    void end(uint64_t client, bool lost);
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
void configure_greeting(pb::Hello &, const HostConfig &, std::string computer, bool accounts);
} // namespace arc::host
