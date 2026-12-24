// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "arc_sign_in.h"
#include "identity.hpp"
#include "session_wake.hpp"
#include <condition_variable>
#include <mutex>
#include <stop_token>

namespace arc::client {
class ClientLogin {
    ArcSignInCallbacks events;
    std::mutex mutex;
    std::condition_variable_any changed;
    std::optional<identity::Fingerprint> comparing;
    std::vector<ArcSignInOption> options;
    bool waiting = false;
    std::optional<desktoparc::v1::ControlMessage> pending;
    Clock::time_point retry_at{};
    std::shared_ptr<SessionWake> wake;
    void ready();

  public:
    explicit ClientLogin(ArcSignInCallbacks callbacks) : events(callbacks) {}
    bool compare(identity::Fingerprint, std::stop_token);
    bool confirm(identity::Fingerprint);
    void begin(identity::Fingerprint, const desktoparc::v1::Hello &, std::shared_ptr<SessionWake>);
    void failed(const desktoparc::v1::SignInResult &);
    void awaiting_approval() { events.awaiting_approval(events.context); }
    bool submit(desktoparc::v1::ControlMessage);
    std::optional<desktoparc::v1::ControlMessage> take();
    void close();
};
} // namespace arc::client
